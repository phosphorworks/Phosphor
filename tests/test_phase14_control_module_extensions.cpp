// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <nightlightscreensdomain.h>
#include <phosphorconfigstore.h>
#include <phosphoripcbridge.h>
#include <screensdomain.h>
#include <sessionpagecontroller.h>

#include <backend/HeadlessBackend.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>

#include <PhosphorControl/ApplicationController.h>
#include <PhosphorControl/ModuleMetadata.h>
#include <PhosphorControl/StagingDomain.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QDir>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLocale>
#include <QMetaObject>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/QQmlExtensionPlugin>

#include <algorithm>
#include <cmath>
#include <memory>

Q_IMPORT_QML_PLUGIN(Phosphor_SettingsPlugin)
Q_IMPORT_QML_PLUGIN(Phosphor_DesignPlugin)
Q_IMPORT_QML_PLUGIN(Phosphor_StylePlugin)
Q_IMPORT_QML_PLUGIN(org_phosphor_controlPlugin)
Q_IMPORT_QML_PLUGIN(org_phosphor_compositor_controlmodulePlugin)

using namespace Phosphor::ControlModule;

namespace {

/// Minimal IPC `outputs` target used to test NightLightScreensDomain without any GPU/compositor.
class FakeOutputsTarget final : public QObject
{
    Q_OBJECT

public:
    QVariantList outputs;
    int setColorManagementCalls = 0;

    Q_INVOKABLE QVariantList list() const
    {
        return outputs;
    }

    Q_INVOKABLE bool setColorManagement(const QString&, double, double, bool)
    {
        ++setColorManagementCalls;
        return true;
    }
};

/// Minimal IPC `session` target used to test dynamic `idleTimesInShell` toggling without any GPU/compositor.
class FakeSessionTarget final : public QObject
{
    Q_OBJECT

public:
    bool idleClaimed = false;

    Q_INVOKABLE QVariantMap status() const
    {
        return {{QStringLiteral("idleClaimed"), idleClaimed}};
    }
};

/// Minimal clean StagingDomain for mock extensions on `phosphor:session`.
class MockTabDomain final : public PhosphorControl::StagingDomain
{
    Q_OBJECT

public:
    explicit MockTabDomain(QObject* parent = nullptr)
        : StagingDomain(parent)
    {
    }

    bool isDirty() const override
    {
        return false;
    }

public Q_SLOTS:
    void apply() override
    {
        Q_EMIT applyResult(true, QString());
    }

    void discard() override
    {
        Q_EMIT discardResult(true, QString());
    }
};

QJsonObject readConfigRoot(const PhosphorConfigStore& store)
{
    QJsonObject root;
    QString err;
    const bool ok = store.readRoot(root, err);
    if (!ok) {
        qWarning("readConfigRoot failed: %s", qPrintable(err));
    }
    return root;
}

void writeConfigRoot(PhosphorConfigStore& store, const QByteArray& json)
{
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &pe);
    QVERIFY2(pe.error == QJsonParseError::NoError && doc.isObject(), qPrintable(pe.errorString()));
    QString err;
    QVERIFY2(store.replaceRootDirect(doc.object(), QStringLiteral("test"), err), qPrintable(err));
}

bool renderItemToPng(QQuickWindow* window, const QString& path)
{
    window->show();
    if (!QTest::qWaitForWindowExposed(window, 3000)) {
        return false;
    }
    // The colors change for a short time after the scheme is set. The picture is ready when it stays the same.
    QImage shot = window->grabWindow();
    int same = 0;
    for (int step = 0; step < 50 && same < 3; ++step) {
        QTest::qWait(100);
        const QImage next = window->grabWindow();
        same = next == shot ? same + 1 : 0;
        shot = next;
    }
    return same == 3 && !shot.isNull() && shot.save(path);
}

QQuickItem* findQuickItemByObjectName(QObject* root, const QString& objectName)
{
    if (!root) {
        return nullptr;
    }
    if (auto* const item = qobject_cast<QQuickItem*>(root)) {
        if (item->objectName() == objectName) {
            return item;
        }
        const QList<QQuickItem*> visualChildren = item->childItems();
        for (QQuickItem* child : visualChildren) {
            if (QQuickItem* found = findQuickItemByObjectName(child, objectName)) {
                return found;
            }
        }
    }
    const QObjectList objChildren = root->children();
    for (QObject* child : objChildren) {
        if (QQuickItem* found = findQuickItemByObjectName(child, objectName)) {
            return found;
        }
    }
    return nullptr;
}

} // namespace

class TestPhase14ControlModuleExtensions final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QQuickStyle::setStyle(QStringLiteral("Phosphor.Style"));
    }

    void metadataParsesExtensionsAndExtensionPoints()
    {
        QFile file(QStringLiteral(PHOSPHOR_MODULE_METADATA_PATH));
        QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(file.errorString()));
        QJsonParseError pe;
        const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &pe);
        QVERIFY2(pe.error == QJsonParseError::NoError && doc.isObject(), qPrintable(pe.errorString()));

        QStringList errors;
        QStringList warnings;
        const PhosphorControl::ModuleMetadata meta =
            PhosphorControl::ModuleMetadata::parse(doc.object(), QLocale::c(), &errors, &warnings);
        QVERIFY2(errors.isEmpty(), qPrintable(errors.join(QLatin1Char('\n'))));
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join(QLatin1Char('\n'))));

        // Request 1: nightLightScreens extension targeting lambent:night-light / screens v1
        const PhosphorControl::ModuleExtensionMetadata* const ext = meta.extension(QStringLiteral("nightLightScreens"));
        QVERIFY(ext != nullptr);
        QCOMPARE(ext->id, QStringLiteral("nightLightScreens"));
        QCOMPARE(ext->target, QStringLiteral("lambent:night-light"));
        QCOMPARE(ext->slot, QStringLiteral("screens"));
        QCOMPARE(ext->targetVersion, 1);
        QCOMPARE(ext->name, QStringLiteral("Screens"));
        QCOMPARE(ext->keywords, (QStringList{QStringLiteral("night light"), QStringLiteral("monitor")}));

        // The tabs on the pages of the placement module
        for (const QString& page : {QStringLiteral("outputs"), QStringLiteral("gestures"), QStringLiteral("xwayland"),
                                    QStringLiteral("plugins"), QStringLiteral("compatibility")}) {
            QCOMPARE(meta.page(page), nullptr);
        }
        const auto isTab = [&meta](const QString& id, const QString& page, const QString& name, int order) {
            const PhosphorControl::ModuleExtensionMetadata* const tab = meta.extension(id);
            return tab && tab->target == page && tab->slot == QLatin1String("tabs") && tab->targetVersion == 1
                && tab->name == name && tab->order == order;
        };
        const QString screens = QStringLiteral("placement:screens");
        QVERIFY(isTab(QStringLiteral("screensArrange"), screens, QStringLiteral("Size and position"), 30));
        QVERIFY(isTab(QStringLiteral("screensColor"), screens, QStringLiteral("Color"), 40));
        QVERIFY(isTab(QStringLiteral("gesturesEdges"), QStringLiteral("placement:gestures"),
                      QStringLiteral("Screen edges"), 20));
        const QString compatibility = QStringLiteral("placement:compatibility");
        QVERIFY(isTab(QStringLiteral("compatibilityGraphics"), compatibility, QStringLiteral("X11 and graphics"), 10));
        QVERIFY(isTab(QStringLiteral("compatibilityPlugins"), compatibility, QStringLiteral("Plugins"), 20));
        const PhosphorControl::ModuleExtensionMetadata* const configuration =
            meta.extension(QStringLiteral("compatibilityConfiguration"));
        QVERIFY(configuration);
        QCOMPARE(configuration->target, compatibility);
        QCOMPARE(configuration->slot, QStringLiteral("configuration"));
        const PhosphorControl::ModuleExtensionMetadata* const surfaces =
            meta.extension(QStringLiteral("shellSurfaces"));
        QVERIFY(surfaces);
        QCOMPARE(surfaces->target, QStringLiteral("placement:rules"));
        QCOMPARE(surfaces->slot, QStringLiteral("shell-surfaces"));
        const PhosphorControl::ModuleExtensionMetadata* const touchpad =
            meta.extension(QStringLiteral("gesturesTouchpad"));
        QVERIFY(touchpad);
        QCOMPARE(touchpad->target, QStringLiteral("placement:gestures"));
        QCOMPARE(touchpad->slot, QStringLiteral("touchpad"));

        // Request 2: session / idle-lock v1 and tabs v1 extension points + preserved anchors
        QCOMPARE(meta.slotVersion(QStringLiteral("session"), QStringLiteral("idle-lock")), 1);
        QCOMPARE(meta.slotVersion(QStringLiteral("session"), QStringLiteral("tabs")), 1);
        const PhosphorControl::ModulePageMetadata* const sessionPage = meta.page(QStringLiteral("session"));
        QVERIFY(sessionPage != nullptr);
        QCOMPARE(sessionPage->anchors,
                 (QStringList{QStringLiteral("lockCommand"), QStringLiteral("lockBeforeSleep"),
                              QStringLiteral("idleLockTimeout"), QStringLiteral("idleDpmsTimeout"),
                              QStringLiteral("xdgAutostart"), QStringLiteral("startupCommands"),
                              QStringLiteral("sessionEnvironment")}));

        // The place of each page among the pages that other modules have below the same heading.
        const auto hasPlace = [&meta](const QString& id, const QString& category, int order) {
            const PhosphorControl::ModulePageMetadata* const page = meta.page(id);
            return page && page->category == category && page->order == order;
        };
        QVERIFY(hasPlace(QStringLiteral("workspaces"), QStringLiteral("window-management"), 30));
        QVERIFY(hasPlace(QStringLiteral("keyboard"), QStringLiteral("input"), 20));
        QVERIFY(hasPlace(QStringLiteral("pointer"), QStringLiteral("input"), 30));
        QVERIFY(hasPlace(QStringLiteral("accessibility"), QStringLiteral("system"), 10));
        QVERIFY(hasPlace(QStringLiteral("session"), QStringLiteral("system"), 20));
    }

    void qmlSourcesArePurePhosphorDesignAndSettings()
    {
        const QStringList paths{
            QStringLiteral(PHOSPHOR_MODULE_QML_DIR "/NightLightScreensExtension.qml"),
            QStringLiteral(PHOSPHOR_MODULE_QML_DIR "/SessionPage.qml"),
        };
        for (const QString& path : paths) {
            QFile f(path);
            QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(path));
            const QString src = QString::fromUtf8(f.readAll());
            QVERIFY2(!src.contains(QLatin1String("org.kde.kirigami")), qPrintable(path));
            QVERIFY2(!src.contains(QLatin1String("QtQuick.Controls")), qPrintable(path));
            QVERIFY2(!src.contains(QLatin1String("%n")), qPrintable(path));
        }
    }

    void nightLightScreensDomainStagesWritesMinimalAndPreservesExisting()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        // Pre-populate config.json with one rich output entry for DP-1 and an unrelated section.
        writeConfigRoot(store, R"({
            "display": {"vrr": "on", "hdr": true},
            "outputs": [
                {
                    "name": "DP-1",
                    "make": "Dell",
                    "model": "U2723QE",
                    "serial": "SER-001",
                    "width": 3840,
                    "height": 2160,
                    "refreshMilliHz": 60000,
                    "x": 0,
                    "y": 0,
                    "scale": 1.5,
                    "transform": "90",
                    "hdr": true,
                    "vrr": "fullscreen",
                    "sdrBrightnessNits": 260,
                    "hdrMinLuminance": 0.05,
                    "hdrMaxLuminance": 450,
                    "customTag": "keep-me"
                }
            ]
        })");

        const QString socketPath = dir.filePath(QStringLiteral("phosphor.sock"));
        FakeOutputsTarget fakeOutputs;
        fakeOutputs.outputs = QVariantList{
            QVariantMap{
                {QStringLiteral("name"), QStringLiteral("DP-1")},
                {QStringLiteral("make"), QStringLiteral("Dell")},
                {QStringLiteral("model"), QStringLiteral("U2723QE")},
                {QStringLiteral("serial"), QStringLiteral("SER-001")},
                {QStringLiteral("nightLight"), true},
            },
            QVariantMap{
                {QStringLiteral("name"), QStringLiteral("HDMI-A-1")},
                {QStringLiteral("make"), QString()},
                {QStringLiteral("model"), QString()},
                {QStringLiteral("serial"), QString()},
                {QStringLiteral("nightLight"), true},
            },
        };

        PhosphorIpc::IpcRouter router;
        QVERIFY(router.registerTarget(QStringLiteral("outputs"), &fakeOutputs));
        QVERIFY(router.start(socketPath));

        PhosphorIpcBridge ipc(socketPath);
        ipc.start();
        QTRY_VERIFY(ipc.isConnected());

        NightLightScreensDomain domain(&store, &ipc);
        QVERIFY(!domain.isDirty());
        QVERIFY(domain.supportsReset());
        QTRY_COMPARE(domain.screens().size(), 2);
        QVERIFY(domain.hasScreens());
        QVERIFY(!domain.isDirty());

        // Toggle both screens off: staged only, NO immediate IPC call, NO immediate disk write.
        QSignalSpy dirtySpy(&domain, &PhosphorControl::StagingDomain::dirtyChanged);
        domain.setScreenNightLight(QStringLiteral("DP-1"), false);
        domain.setScreenNightLight(QStringLiteral("HDMI-A-1"), false);
        QVERIFY(domain.isDirty());
        QCOMPARE(dirtySpy.count(), 1);
        QCOMPARE(fakeOutputs.setColorManagementCalls, 0);
        // Disk still untouched before apply().
        QCOMPARE(readConfigRoot(store).value(QLatin1String("outputs")).toArray().size(), 1);
        QVERIFY(!readConfigRoot(store)
                     .value(QLatin1String("outputs"))
                     .toArray()
                     .at(0)
                     .toObject()
                     .contains(QLatin1String("nightLight")));

        // Apply: updates ONLY `nightLight` on DP-1 and creates minimal short entry for HDMI-A-1.
        QSignalSpy applySpy(&domain, &PhosphorControl::StagingDomain::applyResult);
        domain.apply();
        QCOMPARE(applySpy.count(), 1);
        QCOMPARE(applySpy.at(0).at(0).toBool(), true);
        QVERIFY(!domain.isDirty());
        QCOMPARE(fakeOutputs.setColorManagementCalls, 0);

        const QJsonObject rootAfter = readConfigRoot(store);
        // Unrelated top-level section preserved.
        QCOMPARE(rootAfter.value(QLatin1String("display")).toObject().value(QLatin1String("vrr")).toString(),
                 QStringLiteral("on"));
        const QJsonArray outputsAfter = rootAfter.value(QLatin1String("outputs")).toArray();
        QCOMPARE(outputsAfter.size(), 2);

        // Existing DP-1 entry: ONLY nightLight added/updated, every other field intact.
        const QJsonObject dp1 = outputsAfter.at(0).toObject();
        QCOMPARE(dp1.value(QLatin1String("name")).toString(), QStringLiteral("DP-1"));
        QCOMPARE(dp1.value(QLatin1String("nightLight")).toBool(), false);
        QCOMPARE(dp1.value(QLatin1String("width")).toInt(), 3840);
        QCOMPARE(dp1.value(QLatin1String("height")).toInt(), 2160);
        QCOMPARE(dp1.value(QLatin1String("refreshMilliHz")).toInt(), 60000);
        QCOMPARE(dp1.value(QLatin1String("x")).toInt(), 0);
        QCOMPARE(dp1.value(QLatin1String("y")).toInt(), 0);
        QCOMPARE(dp1.value(QLatin1String("scale")).toDouble(), 1.5);
        QCOMPARE(dp1.value(QLatin1String("transform")).toString(), QStringLiteral("90"));
        QCOMPARE(dp1.value(QLatin1String("hdr")).toBool(), true);
        QCOMPARE(dp1.value(QLatin1String("vrr")).toString(), QStringLiteral("fullscreen"));
        QCOMPARE(dp1.value(QLatin1String("sdrBrightnessNits")).toDouble(), 260.0);
        QCOMPARE(dp1.value(QLatin1String("hdrMinLuminance")).toDouble(), 0.05);
        QCOMPARE(dp1.value(QLatin1String("hdrMaxLuminance")).toDouble(), 450.0);
        QCOMPARE(dp1.value(QLatin1String("customTag")).toString(), QStringLiteral("keep-me"));

        // New HDMI-A-1 short entry: ONLY name + nightLight, zero bogus keys!
        const QJsonObject hdmi = outputsAfter.at(1).toObject();
        QCOMPARE(hdmi.keys().size(), 2);
        QCOMPARE(hdmi.value(QLatin1String("name")).toString(), QStringLiteral("HDMI-A-1"));
        QCOMPARE(hdmi.value(QLatin1String("nightLight")).toBool(), false);

        // Stage change and discard: reverts cleanly and emits discardResult(true, {}).
        domain.setScreenNightLight(QStringLiteral("HDMI-A-1"), true);
        QVERIFY(domain.isDirty());
        QSignalSpy discardSpy(&domain, &PhosphorControl::StagingDomain::discardResult);
        domain.discard();
        QCOMPARE(discardSpy.count(), 1);
        QCOMPARE(discardSpy.at(0).at(0).toBool(), true);
        QVERIFY(!domain.isDirty());
        QCOMPARE(domain.screens().at(1).toMap().value(QLatin1String("nightLight")).toBool(), false);

        // Reset to defaults: stages nightLight=true for both screens without applying yet.
        domain.resetToDefaults();
        QVERIFY(domain.isDirty());
        QCOMPARE(domain.screens().at(0).toMap().value(QLatin1String("nightLight")).toBool(), true);
        QCOMPARE(domain.screens().at(1).toMap().value(QLatin1String("nightLight")).toBool(), true);
        domain.apply();
        QVERIFY(!domain.isDirty());
        const QJsonArray resetOutputs = readConfigRoot(store).value(QLatin1String("outputs")).toArray();
        QCOMPARE(resetOutputs.at(0).toObject().value(QLatin1String("nightLight")).toBool(), true);
        QCOMPARE(resetOutputs.at(0).toObject().value(QLatin1String("scale")).toDouble(), 1.5);
        QCOMPARE(resetOutputs.at(1).toObject().value(QLatin1String("nightLight")).toBool(), true);
        QCOMPARE(resetOutputs.at(1).toObject().keys().size(), 2);

        // Disconnect clears connected screens and sets hasScreens to false.
        ipc.stop();
        QTRY_VERIFY(!domain.hasScreens());
        QVERIFY(domain.screens().isEmpty());
        QVERIFY(!domain.isDirty());
    }

    void nightLightScreensDomainUpdatesActiveDisplayProfile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        writeConfigRoot(store, R"({
            "activeDisplayProfile": "dock",
            "outputs": [{"name": "DP-1", "scale": 1.0}],
            "displayProfiles": [
                {
                    "name": "dock",
                    "outputs": [
                        {"name": "DP-1", "scale": 1.25, "width": 2560, "height": 1440}
                    ]
                },
                {
                    "name": "mobile",
                    "outputs": [
                        {"name": "eDP-1", "scale": 2.0}
                    ]
                }
            ]
        })");

        NightLightScreensDomain domain(&store, nullptr);
        domain.setConnectedOutputs({
            QVariantMap{{QStringLiteral("name"), QStringLiteral("DP-1")}, {QStringLiteral("nightLight"), true}},
        });
        QVERIFY(domain.hasScreens());
        domain.setScreenNightLight(QStringLiteral("DP-1"), false);
        domain.apply();

        const QJsonObject root = readConfigRoot(store);
        // Top-level outputs untouched.
        QVERIFY(!root.value(QLatin1String("outputs")).toArray().at(0).toObject().contains(QLatin1String("nightLight")));
        const QJsonArray profiles = root.value(QLatin1String("displayProfiles")).toArray();
        QCOMPARE(profiles.size(), 2);
        const QJsonObject dockOut =
            profiles.at(0).toObject().value(QLatin1String("outputs")).toArray().at(0).toObject();
        QCOMPARE(dockOut.value(QLatin1String("nightLight")).toBool(), false);
        QCOMPARE(dockOut.value(QLatin1String("scale")).toDouble(), 1.25);
        QCOMPARE(dockOut.value(QLatin1String("width")).toInt(), 2560);
        // Mobile profile untouched.
        QCOMPARE(profiles.at(1)
                     .toObject()
                     .value(QLatin1String("outputs"))
                     .toArray()
                     .at(0)
                     .toObject()
                     .value(QLatin1String("name"))
                     .toString(),
                 QStringLiteral("eDP-1"));
    }

    void nightLightScreensTwinMonitorsDoNotCollide()
    {
        // Case A: Twin monitors with identical make/model and empty serial -> connector-only short entry.
        {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
            NightLightScreensDomain domain(&store, nullptr);
            domain.setConnectedOutputs({
                QVariantMap{
                    {QStringLiteral("name"), QStringLiteral("DP-1")},
                    {QStringLiteral("make"), QStringLiteral("Dell")},
                    {QStringLiteral("model"), QStringLiteral("U2723QE")},
                    {QStringLiteral("serial"), QString()},
                    {QStringLiteral("nightLight"), true},
                },
                QVariantMap{
                    {QStringLiteral("name"), QStringLiteral("DP-2")},
                    {QStringLiteral("make"), QStringLiteral("Dell")},
                    {QStringLiteral("model"), QStringLiteral("U2723QE")},
                    {QStringLiteral("serial"), QString()},
                    {QStringLiteral("nightLight"), true},
                },
            });

            domain.setScreenNightLight(QStringLiteral("DP-1"), false);
            QSignalSpy nlSpy(&domain, &NightLightScreensDomain::nightLightChanged);
            QSignalSpy screensSpy(&domain, &NightLightScreensDomain::screensChanged);
            domain.apply();
            // Effective state already matched the staged values -> no redundant change signals on apply().
            QCOMPARE(nlSpy.count(), 0);
            QCOMPARE(screensSpy.count(), 0);

            const QJsonArray outputs = readConfigRoot(store).value(QLatin1String("outputs")).toArray();
            QCOMPARE(outputs.size(), 1);
            const QJsonObject dp1 = outputs.at(0).toObject();
            QCOMPARE(dp1.keys().size(), 2);
            QCOMPARE(dp1.value(QLatin1String("name")).toString(), QStringLiteral("DP-1"));
            QCOMPARE(dp1.value(QLatin1String("nightLight")).toBool(), false);
            QVERIFY(!dp1.contains(QLatin1String("make")));
            QVERIFY(!dp1.contains(QLatin1String("model")));
            QVERIFY(!dp1.contains(QLatin1String("serial")));

            // Sibling DP-2 must NOT match DP-1's connector-only entry.
            QCOMPARE(domain.nightLightByScreen().value(QStringLiteral("DP-1")).toBool(), false);
            QCOMPARE(domain.nightLightByScreen().value(QStringLiteral("DP-2")).toBool(), true);
        }

        // Case B: Twin monitors with identical make/model and shared non-empty serial -> connector-only short entry.
        {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
            NightLightScreensDomain domain(&store, nullptr);
            domain.setConnectedOutputs({
                QVariantMap{
                    {QStringLiteral("name"), QStringLiteral("DP-1")},
                    {QStringLiteral("make"), QStringLiteral("Dell")},
                    {QStringLiteral("model"), QStringLiteral("U2723QE")},
                    {QStringLiteral("serial"), QStringLiteral("00000000")},
                    {QStringLiteral("nightLight"), true},
                },
                QVariantMap{
                    {QStringLiteral("name"), QStringLiteral("DP-2")},
                    {QStringLiteral("make"), QStringLiteral("Dell")},
                    {QStringLiteral("model"), QStringLiteral("U2723QE")},
                    {QStringLiteral("serial"), QStringLiteral("00000000")},
                    {QStringLiteral("nightLight"), true},
                },
            });

            domain.setScreenNightLight(QStringLiteral("DP-1"), false);
            domain.apply();

            const QJsonArray outputs = readConfigRoot(store).value(QLatin1String("outputs")).toArray();
            QCOMPARE(outputs.size(), 1);
            const QJsonObject dp1 = outputs.at(0).toObject();
            QCOMPARE(dp1.keys().size(), 2);
            QCOMPARE(dp1.value(QLatin1String("name")).toString(), QStringLiteral("DP-1"));
            QCOMPARE(dp1.value(QLatin1String("nightLight")).toBool(), false);
            QCOMPARE(domain.nightLightByScreen().value(QStringLiteral("DP-1")).toBool(), false);
            QCOMPARE(domain.nightLightByScreen().value(QStringLiteral("DP-2")).toBool(), true);
        }

        // Case C: Existing serial-less EDID entry for DP-1 must NOT be overwritten when toggling sibling DP-2.
        {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
            writeConfigRoot(store, R"({
                "outputs": [
                    {
                        "name": "DP-1",
                        "make": "Dell",
                        "model": "U2723QE",
                        "width": 2560,
                        "height": 1440
                    }
                ]
            })");

            NightLightScreensDomain domain(&store, nullptr);
            domain.setConnectedOutputs({
                QVariantMap{
                    {QStringLiteral("name"), QStringLiteral("DP-1")},
                    {QStringLiteral("make"), QStringLiteral("Dell")},
                    {QStringLiteral("model"), QStringLiteral("U2723QE")},
                    {QStringLiteral("serial"), QString()},
                    {QStringLiteral("nightLight"), true},
                },
                QVariantMap{
                    {QStringLiteral("name"), QStringLiteral("DP-2")},
                    {QStringLiteral("make"), QStringLiteral("Dell")},
                    {QStringLiteral("model"), QStringLiteral("U2723QE")},
                    {QStringLiteral("serial"), QString()},
                    {QStringLiteral("nightLight"), true},
                },
            });

            domain.setScreenNightLight(QStringLiteral("DP-2"), false);
            domain.apply();

            const QJsonArray outputs = readConfigRoot(store).value(QLatin1String("outputs")).toArray();
            QCOMPARE(outputs.size(), 2);
            const QJsonObject dp1 = outputs.at(0).toObject();
            QCOMPARE(dp1.value(QLatin1String("name")).toString(), QStringLiteral("DP-1"));
            QVERIFY(!dp1.contains(QLatin1String("nightLight")));
            QCOMPARE(dp1.value(QLatin1String("width")).toInt(), 2560);

            const QJsonObject dp2 = outputs.at(1).toObject();
            QCOMPARE(dp2.value(QLatin1String("name")).toString(), QStringLiteral("DP-2"));
            QCOMPARE(dp2.value(QLatin1String("nightLight")).toBool(), false);

            QCOMPARE(domain.nightLightByScreen().value(QStringLiteral("DP-1")).toBool(), true);
            QCOMPARE(domain.nightLightByScreen().value(QStringLiteral("DP-2")).toBool(), false);
        }

        // Case D: activeDisplayProfile longer than 64 chars is ignored (matches PhosphorConfigManager).
        {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
            const QString overlongName(65, QLatin1Char('a'));
            const QJsonObject rootObj{
                {QStringLiteral("activeDisplayProfile"), overlongName},
                {QStringLiteral("outputs"), QJsonArray{QJsonObject{{QStringLiteral("name"), QStringLiteral("DP-1")}}}},
                {QStringLiteral("displayProfiles"),
                 QJsonArray{QJsonObject{
                     {QStringLiteral("name"), overlongName},
                     {QStringLiteral("outputs"),
                      QJsonArray{QJsonObject{{QStringLiteral("name"), QStringLiteral("DP-1")}}}},
                 }}},
            };
            QString err;
            QVERIFY2(store.replaceRootDirect(rootObj, QStringLiteral("test"), err), qPrintable(err));

            NightLightScreensDomain domain(&store, nullptr);
            domain.setConnectedOutputs({
                QVariantMap{{QStringLiteral("name"), QStringLiteral("DP-1")}, {QStringLiteral("nightLight"), true}},
            });
            domain.setScreenNightLight(QStringLiteral("DP-1"), false);
            domain.apply();

            const QJsonObject after = readConfigRoot(store);
            QCOMPARE(after.value(QLatin1String("outputs"))
                         .toArray()
                         .at(0)
                         .toObject()
                         .value(QLatin1String("nightLight"))
                         .toBool(),
                     false);
            QVERIFY(!after.value(QLatin1String("displayProfiles"))
                         .toArray()
                         .at(0)
                         .toObject()
                         .value(QLatin1String("outputs"))
                         .toArray()
                         .at(0)
                         .toObject()
                         .contains(QLatin1String("nightLight")));
        }
    }

    void phosphorConfigManagerShortNightLightEntryPreservesFallbackAndLiveState()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString configPath = dir.filePath(QStringLiteral("config.json"));
        PhosphorConfigStore store(configPath);
        writeConfigRoot(store, R"({
            "display": {
                "newOutputFallback": {
                    "placement": "right",
                    "scale": 1.25,
                    "vrr": "fullscreen",
                    "hdr": true
                }
            },
            "outputs": [
                {
                    "name": "DP-1",
                    "width": 1920,
                    "height": 1080,
                    "x": 0,
                    "y": 0,
                    "scale": 1.0,
                    "primary": true
                }
            ]
        })");

        const QByteArray oldRuntimeDir = qgetenv("XDG_RUNTIME_DIR");
        qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
        const auto runtimeDirGuard = qScopeGuard([&] {
            if (oldRuntimeDir.isNull()) {
                qunsetenv("XDG_RUNTIME_DIR");
            } else {
                qputenv("XDG_RUNTIME_DIR", oldRuntimeDir);
            }
        });

        Phosphor::OutputSpec primarySpec;
        primarySpec.name = "DP-1";
        primarySpec.width = 1920;
        primarySpec.height = 1080;
        primarySpec.hdrCapable = true;

        Phosphor::Compositor compositor;
        QVERIFY(compositor.init(
            std::make_unique<Phosphor::HeadlessBackend>(std::vector<Phosphor::OutputSpec>{primarySpec}), "p-ext-nl"));
        const auto shutdownGuard = qScopeGuard([&] {
            compositor.shutdown();
        });
        const Phosphor::OutputId dp1Id = compositor.outputByName("DP-1");
        QVERIFY(dp1Id.isValid());

        Phosphor::OutputSpec secondarySpec;
        secondarySpec.name = "HDMI-A-1";
        secondarySpec.width = 1920;
        secondarySpec.height = 1080;
        secondarySpec.hdrCapable = true;
        const Phosphor::OutputId hdmiId = compositor.addOutput(secondarySpec);
        QVERIFY(hdmiId.isValid());

        Phosphor::PhosphorConfigManager configMgr(configPath);
        QVERIFY(configMgr.reload());
        configMgr.applyOutputs(compositor);

        const Phosphor::OutputHot* hdmiHot = compositor.outputs().hot(hdmiId);
        QVERIFY(hdmiHot != nullptr);
        QCOMPARE(hdmiHot->logicalGeometry.x, 1920);
        QVERIFY(std::abs(hdmiHot->fractionalScale - 1.25) < 1e-4);
        QCOMPARE(hdmiHot->vrrOverride, std::optional<Phosphor::VrrMode>(Phosphor::VrrMode::Fullscreen));
        QCOMPARE(hdmiHot->hdrEnabled, true);
        QCOMPARE(hdmiHot->nightLightEnabled, true);

        // Set live overrides (directScanout, vfrIdle, HDR luminance, mirror on a third output).
        QVERIFY(compositor.setOutputDirectScanout(hdmiId, true));
        QVERIFY(compositor.setOutputVfrOverride(hdmiId, true));
        QVERIFY(compositor.setOutputColorManagement(hdmiId, 0.05f, 500.0f, true));

        // Write short nightLight-only entries via NightLightScreensDomain::apply() for HDMI-A-1 and not-yet-hotplugged
        // DP-2.
        NightLightScreensDomain domain(&store, nullptr);
        domain.setConnectedOutputs({
            QVariantMap{{QStringLiteral("name"), QStringLiteral("HDMI-A-1")}, {QStringLiteral("nightLight"), true}},
            QVariantMap{{QStringLiteral("name"), QStringLiteral("DP-2")}, {QStringLiteral("nightLight"), true}},
        });
        domain.setScreenNightLight(QStringLiteral("HDMI-A-1"), false);
        domain.setScreenNightLight(QStringLiteral("DP-2"), false);
        domain.apply();

        QVERIFY(configMgr.reload());
        configMgr.applyOutputs(compositor);

        hdmiHot = compositor.outputs().hot(hdmiId);
        QVERIFY(hdmiHot != nullptr);
        // ONLY nightLight changed; fallback & live settings are intact!
        QCOMPARE(hdmiHot->nightLightEnabled, false);
        QCOMPARE(hdmiHot->logicalGeometry.x, 1920);
        QVERIFY(std::abs(hdmiHot->fractionalScale - 1.25) < 1e-4);
        QCOMPARE(hdmiHot->vrrOverride, std::optional<Phosphor::VrrMode>(Phosphor::VrrMode::Fullscreen));
        QCOMPARE(hdmiHot->hdrEnabled, true);
        QCOMPARE(hdmiHot->directScanoutOverride, std::optional<bool>(true));
        QCOMPARE(hdmiHot->vfrIdleOverride, std::optional<bool>(true));
        QVERIFY(std::abs(hdmiHot->hdrMinLuminanceNits - 0.05f) < 1e-4f);
        QVERIFY(std::abs(hdmiHot->hdrMaxLuminanceNits - 500.0f) < 1e-4f);

        // Hotplug DP-2 (which already has a short nightLight-only entry): must STILL receive newOutputFallback!
        Phosphor::OutputSpec hotplugSpec;
        hotplugSpec.name = "DP-2";
        hotplugSpec.width = 1920;
        hotplugSpec.height = 1080;
        hotplugSpec.hdrCapable = true;
        const Phosphor::OutputId dp2Id = compositor.addOutput(hotplugSpec);
        QVERIFY(dp2Id.isValid());
        QVERIFY(configMgr.applyOutputConfig(compositor, dp2Id));

        const Phosphor::OutputHot* dp2Hot = compositor.outputs().hot(dp2Id);
        QVERIFY(dp2Hot != nullptr);
        QCOMPARE(dp2Hot->nightLightEnabled, false);
        QVERIFY(dp2Hot->logicalGeometry.x > 1920);
        QVERIFY(std::abs(dp2Hot->fractionalScale - 1.25) < 1e-4);
        QCOMPARE(dp2Hot->vrrOverride, std::optional<Phosphor::VrrMode>(Phosphor::VrrMode::Fullscreen));
        QCOMPARE(dp2Hot->hdrEnabled, true);

        // Live mirror on DP-2 must survive a config reload with a short nightLight-only entry.
        QVERIFY(compositor.setOutputMirror(dp2Id, dp1Id));
        QCOMPARE(compositor.outputs().hot(dp2Id)->mirrorOf, dp1Id);
        QVERIFY(configMgr.reload());
        configMgr.applyOutputs(compositor);
        QCOMPARE(compositor.outputs().hot(dp2Id)->mirrorOf, dp1Id);
        QCOMPARE(compositor.outputs().hot(dp2Id)->nightLightEnabled, false);
    }

    void screensDomainReloadsSilentlyAfterNightLightApply()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        writeConfigRoot(store, R"({
            "outputs": [
                {
                    "name": "DP-1",
                    "width": 2560,
                    "height": 1440,
                    "scale": 1.25
                }
            ]
        })");

        ScreensDomain screens(&store, nullptr);
        NightLightScreensDomain nlDomain(&store, nullptr);
        nlDomain.setConnectedOutputs({
            QVariantMap{{QStringLiteral("name"), QStringLiteral("DP-1")}, {QStringLiteral("nightLight"), true}},
        });

        QSignalSpy valuesSpy(&screens, &ScreensDomain::valuesChanged);
        QSignalSpy discardSpy(&screens, &PhosphorControl::StagingDomain::discardResult);

        nlDomain.setScreenNightLight(QStringLiteral("DP-1"), false);
        nlDomain.apply();

        // ScreensDomain silently reloaded without emitting discardResult.
        QCOMPARE(valuesSpy.count(), 1);
        QCOMPARE(discardSpy.count(), 0);
        QVERIFY(!screens.isDirty());
        QCOMPARE(screens.savedScreens().size(), 1);
        QCOMPARE(screens.savedScreens().at(0).toMap().value(QLatin1String("nightLight")).toBool(), false);

        // Removing the entry updated by NightLightScreensDomain::apply() must succeed cleanly on disk.
        QVERIFY(screens.removeSavedScreen(0));
        QVERIFY(screens.isDirty());
        screens.apply();
        QVERIFY(!screens.isDirty());
        QVERIFY(readConfigRoot(store).value(QLatin1String("outputs")).toArray().isEmpty());

        // When ScreensDomain is dirty, a NightLightScreensDomain write must NOT clobber staged edits.
        screens.setHdr(true);
        QVERIFY(screens.isDirty());
        nlDomain.setScreenNightLight(QStringLiteral("DP-1"), false);
        nlDomain.apply();
        QVERIFY(screens.isDirty());
        QCOMPARE(screens.hdr(), true);
    }

    void nightLightScreensQmlSectionShownAndStaging()
    {
        QTest::failOnWarning(QRegularExpression(QStringLiteral("\\.qml:\\d+")));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        NightLightScreensDomain domain(&store, nullptr);
        PhosphorControl::ApplicationController app;

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("testApp"), &app);
        engine.rootContext()->setContextProperty(QStringLiteral("testDomain"), &domain);

        const QByteArray hostQml = R"(
            import QtQuick
            import Phosphor.Design
            import Phosphor.Settings

            Item {
                width: 640
                height: 400

                ExtensionFrame {
                    id: frame
                    objectName: "testExtensionFrame"
                    width: parent.width
                    extensionId: "phosphor:nightLightScreens"
                    moduleName: "Phosphor"
                    modulePageId: ""
                    qmlSource: "qrc:/qt/qml/org/phosphor/compositor/controlmodule/qml/NightLightScreensExtension.qml"
                    domain: testDomain
                    failed: false
                    moduleFailed: false
                    disabledAfterCrash: false
                    error: ""
                    settingsApp: testApp
                    showCaption: false
                }
            }
        )";

        QQmlComponent component(&engine);
        component.setData(hostQml, QUrl(QStringLiteral("inline-nl.qml")));
        QVERIFY2(!component.isError(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> rootObj(component.create());
        QVERIFY2(rootObj, qPrintable(component.errorString()));

        auto* const frame = findQuickItemByObjectName(rootObj.get(), QStringLiteral("testExtensionFrame"));
        QVERIFY(frame != nullptr);

        // 0 screens -> sectionShown is false, frame.shown is false.
        QTRY_VERIFY(findQuickItemByObjectName(rootObj.get(), QStringLiteral("nightLightScreensRow")) != nullptr);
        auto* const expandRow = findQuickItemByObjectName(rootObj.get(), QStringLiteral("nightLightScreensRow"));
        QCOMPARE(expandRow->property("sectionShown").toBool(), false);
        QCOMPARE(frame->property("shown").toBool(), false);
        QCOMPARE(expandRow->property("expanded").toBool(), true);
        QCOMPARE(expandRow->property("text").toString(), QStringLiteral("Screens"));

        // 2 connected screens -> sectionShown flips to true, switches reflect state.
        domain.setConnectedOutputs({
            QVariantMap{{QStringLiteral("name"), QStringLiteral("DP-1")}, {QStringLiteral("nightLight"), true}},
            QVariantMap{{QStringLiteral("name"), QStringLiteral("DP-2")}, {QStringLiteral("nightLight"), false}},
        });
        QTRY_COMPARE(expandRow->property("sectionShown").toBool(), true);
        QCOMPARE(frame->property("shown").toBool(), true);

        QTRY_VERIFY(findQuickItemByObjectName(rootObj.get(), QStringLiteral("nightLightScreenSwitch:DP-1")) != nullptr);
        auto* const sw1 = findQuickItemByObjectName(rootObj.get(), QStringLiteral("nightLightScreenSwitch:DP-1"));
        auto* const sw2 = findQuickItemByObjectName(rootObj.get(), QStringLiteral("nightLightScreenSwitch:DP-2"));
        QVERIFY(sw1 != nullptr);
        QVERIFY(sw2 != nullptr);
        QCOMPARE(sw1->property("checked").toBool(), true);
        QCOMPARE(sw2->property("checked").toBool(), false);

        // User toggles DP-1 switch -> stages change without applying yet.
        QVERIFY(QMetaObject::invokeMethod(sw1, "toggle"));
        QVERIFY(QMetaObject::invokeMethod(sw1, "toggled"));
        QVERIFY(domain.isDirty());
        QCOMPARE(sw1->property("checked").toBool(), false);

        // Discard restores DP-1 switch back to true (Binding.RestoreNone keeps binding alive).
        domain.discard();
        QVERIFY(!domain.isDirty());
        QCOMPARE(sw1->property("checked").toBool(), true);

        // Clearing screens hides the frame again.
        domain.setConnectedOutputs({});
        QCOMPARE(expandRow->property("sectionShown").toBool(), false);
        QCOMPARE(frame->property("shown").toBool(), false);
    }

    void sessionPageQmlAnchorsAndTabExtensionSlot()
    {
        QTest::failOnWarning(QRegularExpression(QStringLiteral("\\.qml:\\d+")));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));

        const QString socketPath = dir.filePath(QStringLiteral("phosphor-session.sock"));
        FakeSessionTarget fakeSession;
        PhosphorIpc::IpcRouter router;
        QVERIFY(router.registerTarget(QStringLiteral("session"), &fakeSession));
        QVERIFY(router.start(socketPath));

        PhosphorIpcBridge ipc(socketPath);
        ipc.start();
        QTRY_VERIFY(ipc.isConnected());

        SessionPageController sessionCtrl(QStringLiteral("phosphor:session"), &store, &ipc);
        QTRY_VERIFY(!sessionCtrl.liveStatus().isEmpty());
        QVERIFY(!sessionCtrl.idleTimesInShell());

        PhosphorControl::ApplicationController app;

        // Mock "When idle" section for `phosphor:session` / `idle-lock` v1.
        const QString mockWhenIdlePath = dir.filePath(QStringLiteral("MockWhenIdleSection.qml"));
        {
            QFile f(mockWhenIdlePath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(R"(
                import QtQuick
                import Phosphor.Design
                import Phosphor.Style as Style

                SettingSection {
                    required property QtObject domain
                    width: parent ? parent.width : Metrics.pageWidth
                    text: "When idle"
                    SettingGroup {
                        width: parent.width
                        SettingRow {
                            objectName: "mockWhenIdleDimRow"
                            text: "Dim screens"
                            Style.Switch { checked: true }
                        }
                    }
                }
            )");
        }
        // Mock "Battery" tab for `phosphor:session` / `tabs` v1.
        const QString mockBatteryPath = dir.filePath(QStringLiteral("MockBatteryTab.qml"));
        {
            QFile f(mockBatteryPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(R"(
                import QtQuick
                import Phosphor.Design

                Column {
                    required property QtObject domain
                    width: parent ? parent.width : Metrics.pageWidth
                    SettingSection {
                        width: parent.width
                        text: "Battery"
                        SettingGroup {
                            width: parent.width
                            SettingRow {
                                objectName: "mockBatteryLowRow"
                                text: "Low battery level"
                            }
                        }
                    }
                }
            )");
        }

        MockTabDomain idleDomain;
        MockTabDomain batteryDomain;
        QObject providerOwner;
        const auto clearProvider = qScopeGuard([&] {
            app.clearExtensionProvider(&providerOwner);
        });

        QQmlEngine engine;
        QQmlComponent component(
            &engine, QUrl(QStringLiteral("qrc:/qt/qml/org/phosphor/compositor/controlmodule/qml/SessionPage.qml")));
        QVERIFY2(!component.isError(), qPrintable(component.errorString()));

        std::unique_ptr<QObject> pageObj(component.createWithInitialProperties({
            {QStringLiteral("controller"), QVariant::fromValue<QObject*>(&sessionCtrl)},
            {QStringLiteral("settingsApp"), QVariant::fromValue<QObject*>(&app)},
            {QStringLiteral("width"), 680},
            {QStringLiteral("height"), 600},
        }));
        QVERIFY2(pageObj, qPrintable(component.errorString()));

        auto* const tabSlot = findQuickItemByObjectName(pageObj.get(), QStringLiteral("sessionTabSlot"));
        QVERIFY(tabSlot != nullptr);

        // The tabs of the bar from the left to the right
        const auto tabTitles = [&pageObj] {
            QList<QQuickItem*> buttons;
            for (const QString& id : {QStringLiteral("environment"), QStringLiteral("startup"),
                                      QStringLiteral("lambent:battery"), QStringLiteral("session")}) {
                QQuickItem* const button =
                    findQuickItemByObjectName(pageObj.get(), QStringLiteral("tab-extension-button:") + id);
                if (button && button->property("visible").toBool()) {
                    buttons.append(button);
                }
            }
            std::ranges::sort(buttons, {}, [](const QQuickItem* button) {
                return button->property("index").toInt();
            });
            QStringList titles;
            for (const QQuickItem* const button : std::as_const(buttons)) {
                titles.append(button->property("text").toString());
            }
            return titles;
        };

        // With no desktop shell, the page has the tabs of Phosphor.
        QTRY_COMPARE(tabSlot->property("shownCount").toInt(), 3);
        QCOMPARE(tabSlot->property("tabBarVisible").toBool(), true);
        QCOMPARE(tabSlot->property("currentTabId").toString(), QStringLiteral("session"));

        auto* const sessionTabButton =
            findQuickItemByObjectName(pageObj.get(), QStringLiteral("tab-extension-button:session"));
        QVERIFY(sessionTabButton != nullptr);
        QCOMPARE(sessionTabButton->property("text").toString(), QStringLiteral("Idle and lock"));

        auto* const idleLockSlotContainer =
            findQuickItemByObjectName(pageObj.get(), QStringLiteral("sessionIdleLockSlotContainer"));
        auto* const idleLockSlot = findQuickItemByObjectName(pageObj.get(), QStringLiteral("sessionIdleLockSlot"));
        QVERIFY(idleLockSlotContainer != nullptr);
        QVERIFY(idleLockSlot != nullptr);
        QCOMPARE(idleLockSlot->property("pageId").toString(), QStringLiteral("phosphor:session"));
        QCOMPARE(idleLockSlot->property("slot").toString(), QStringLiteral("idle-lock"));
        QCOMPARE(idleLockSlot->property("shownCount").toInt(), 0);
        QCOMPARE(idleLockSlotContainer->isVisible(), false);
        QCOMPARE(idleLockSlot->isVisible(), false);

        // Inline dimmed-rows notice is removed completely.
        QVERIFY(findQuickItemByObjectName(pageObj.get(), QStringLiteral("sessionIdleInShellNotice")) == nullptr);

        // Fallback Phosphor idle section sits above the Lock section when !idleTimesInShell.
        auto* const idleSection =
            findQuickItemByObjectName(pageObj.get(), QStringLiteral("sessionIdleTimeoutsSection"));
        auto* const lockSection = findQuickItemByObjectName(pageObj.get(), QStringLiteral("sessionLockSection"));
        QVERIFY(idleSection != nullptr);
        QVERIFY(lockSection != nullptr);
        QCOMPARE(idleSection->isVisible(), true);
        QCOMPARE(lockSection->isVisible(), true);
        QQuickItem* const tabColumn = idleSection->parentItem();
        QVERIFY(tabColumn != nullptr);
        const QList<QQuickItem*> tabChildren = tabColumn->childItems();
        QVERIFY(tabChildren.indexOf(idleLockSlotContainer) >= 0);
        QVERIFY(tabChildren.indexOf(idleSection) > tabChildren.indexOf(idleLockSlotContainer));
        QVERIFY(tabChildren.indexOf(lockSection) > tabChildren.indexOf(idleSection));

        // Verify all 4 controls and anchors exist and resolve when !idleTimesInShell.
        QTRY_VERIFY(findQuickItemByObjectName(pageObj.get(), QStringLiteral("lockCommandRow")) != nullptr);
        QVERIFY(findQuickItemByObjectName(pageObj.get(), QStringLiteral("lockBeforeSleepRow")) != nullptr);
        QVERIFY(findQuickItemByObjectName(pageObj.get(), QStringLiteral("idleLockTimeoutRow")) != nullptr);
        QVERIFY(findQuickItemByObjectName(pageObj.get(), QStringLiteral("idleDpmsTimeoutRow")) != nullptr);

        for (const QString& anchor : {QStringLiteral("lockCommand"), QStringLiteral("lockBeforeSleep"),
                                      QStringLiteral("idleLockTimeout"), QStringLiteral("idleDpmsTimeout")}) {
            QVERIFY(QMetaObject::invokeMethod(pageObj.get(), "revealAnchor", Q_ARG(QVariant, anchor)));
            QCOMPARE(pageObj->property("_pendingRevealAnchor").toString(), QString());
        }

        // Verify controls bind to controller.
        auto* const sleepSwitch = findQuickItemByObjectName(pageObj.get(), QStringLiteral("lockBeforeSleepControl"));
        QVERIFY(sleepSwitch != nullptr);
        QCOMPARE(sleepSwitch->property("checked").toBool(), true);
        QVERIFY(QMetaObject::invokeMethod(sleepSwitch, "toggle"));
        QVERIFY(QMetaObject::invokeMethod(sleepSwitch, "toggled"));
        QCOMPARE(sessionCtrl.lockBeforeSleep(), false);
        QVERIFY(sessionCtrl.isDirty());
        sessionCtrl.discard();
        QCOMPARE(sleepSwitch->property("checked").toBool(), true);

        // Inject mock "When idle" section into `idle-lock` AND mock "Battery" tab into `tabs`.
        QVERIFY(app.setExtensionProvider(&providerOwner, [&](const QString& pageId, const QString& slot) {
            if (pageId != QLatin1String("phosphor:session")) {
                return QVariantList{};
            }
            if (slot == QLatin1String("idle-lock")) {
                return QVariantList{
                    QVariantMap{
                        {QStringLiteral("id"), QStringLiteral("lambent:whenIdle")},
                        {QStringLiteral("moduleId"), QStringLiteral("lambent")},
                        {QStringLiteral("moduleName"), QStringLiteral("Lambent")},
                        {QStringLiteral("name"), QStringLiteral("When idle")},
                        {QStringLiteral("icon"), QString()},
                        {QStringLiteral("order"), 10},
                        {QStringLiteral("modulePageId"), QStringLiteral("lambent:idle")},
                        {QStringLiteral("qmlSource"), QUrl::fromLocalFile(mockWhenIdlePath)},
                        {QStringLiteral("domain"), QVariant::fromValue<QObject*>(&idleDomain)},
                    },
                };
            }
            if (slot == QLatin1String("tabs")) {
                return QVariantList{
                    QVariantMap{
                        {QStringLiteral("id"), QStringLiteral("lambent:battery")},
                        {QStringLiteral("moduleId"), QStringLiteral("lambent")},
                        {QStringLiteral("moduleName"), QStringLiteral("Lambent")},
                        {QStringLiteral("name"), QStringLiteral("Battery")},
                        {QStringLiteral("icon"), QString()},
                        {QStringLiteral("order"), 1},
                        {QStringLiteral("modulePageId"), QStringLiteral("lambent:idle")},
                        {QStringLiteral("qmlSource"), QUrl::fromLocalFile(mockBatteryPath)},
                        {QStringLiteral("domain"), QVariant::fromValue<QObject*>(&batteryDomain)},
                    },
                };
            }
            return QVariantList{};
        }));
        app.notifyExtensionsChanged(QStringLiteral("phosphor:session"));

        // The battery tab of the shell goes after "Idle and lock".
        QTRY_COMPARE(tabSlot->property("shownCount").toInt(), 4);
        QTRY_COMPARE(tabTitles(),
                     (QStringList{QStringLiteral("Idle and lock"), QStringLiteral("Battery"), QStringLiteral("Startup"),
                                  QStringLiteral("Environment")}));
        QCOMPARE(tabSlot->property("extensionCount").toInt(), 1);

        // While idleClaimed is false, the `idle-lock` slot loads its extension frame, but its container stays hidden
        // so only Phosphor's fallback "When idle" section is shown.
        QTRY_COMPARE(idleLockSlot->property("shownCount").toInt(), 1);
        QTRY_VERIFY(findQuickItemByObjectName(idleLockSlot, QStringLiteral("mockWhenIdleDimRow")) != nullptr);
        QCOMPARE(idleLockSlotContainer->isVisible(), false);
        QCOMPARE(idleSection->isVisible(), true);
        QVERIFY(tabColumn->childItems().indexOf(idleLockSlotContainer) < tabColumn->childItems().indexOf(lockSection));

        // Claim idle in shell: fallback Phosphor idle section hides, and the `idle-lock` extension container becomes
        // visible and takes its search anchors.
        fakeSession.idleClaimed = true;
        sessionCtrl.refreshStatus();
        QTRY_VERIFY(sessionCtrl.idleTimesInShell());
        QCOMPARE(idleSection->isVisible(), false);
        QCOMPARE(idleLockSlotContainer->isVisible(), true);
        QCOMPARE(idleLockSlot->isVisible(), true);
        QVERIFY(findQuickItemByObjectName(pageObj.get(), QStringLiteral("sessionIdleInShellNotice")) == nullptr);

        // Select Battery tab and verify its content loads.
        bool selected = false;
        QVERIFY(QMetaObject::invokeMethod(tabSlot, "selectTab", Q_RETURN_ARG(bool, selected),
                                          Q_ARG(QString, QStringLiteral("lambent:battery"))));
        QVERIFY(selected);
        QCOMPARE(tabSlot->property("currentTabId").toString(), QStringLiteral("lambent:battery"));
        QTRY_VERIFY(findQuickItemByObjectName(pageObj.get(), QStringLiteral("mockBatteryLowRow")) != nullptr);

        // The search for a hidden time of Phosphor shows the times of the shell.
        for (const QString& anchor : {QStringLiteral("idleLockTimeout"), QStringLiteral("idleDpmsTimeout")}) {
            QVERIFY(QMetaObject::invokeMethod(tabSlot, "selectTab", Q_RETURN_ARG(bool, selected),
                                              Q_ARG(QString, QStringLiteral("lambent:battery"))));
            QVERIFY(selected);
            QVERIFY(QMetaObject::invokeMethod(pageObj.get(), "revealAnchor", Q_ARG(QVariant, anchor)));
            QCOMPARE(pageObj->property("_pendingRevealAnchor").toString(), QString());
            QCOMPARE(tabSlot->property("currentTabId").toString(), QStringLiteral("session"));
            QCOMPARE(pageObj->property("_searchAnchors").toMap().value(anchor).value<QQuickItem*>(),
                     idleLockSlotContainer);
        }
        QVERIFY(QMetaObject::invokeMethod(tabSlot, "selectTab", Q_RETURN_ARG(bool, selected),
                                          Q_ARG(QString, QStringLiteral("lambent:battery"))));
        QVERIFY(selected);

        // Extension anchor inside idleLockSlot switches back to the "Idle and lock" tab.
        QVERIFY(QMetaObject::invokeMethod(pageObj.get(), "revealAnchor",
                                          Q_ARG(QVariant, QStringLiteral("lambent:whenIdle"))));
        QCOMPARE(pageObj->property("_pendingRevealAnchor").toString(), QString());
        QCOMPARE(tabSlot->property("currentTabId").toString(), QStringLiteral("session"));

        // Revealing a Lock anchor switches back to the "Idle and lock" tab as well.
        QVERIFY(QMetaObject::invokeMethod(tabSlot, "selectTab", Q_RETURN_ARG(bool, selected),
                                          Q_ARG(QString, QStringLiteral("lambent:battery"))));
        QVERIFY(selected);
        QVERIFY(
            QMetaObject::invokeMethod(pageObj.get(), "revealAnchor", Q_ARG(QVariant, QStringLiteral("lockCommand"))));
        QCOMPARE(pageObj->property("_pendingRevealAnchor").toString(), QString());
        QCOMPARE(tabSlot->property("currentTabId").toString(), QStringLiteral("session"));

        // Release idle claim: fallback Phosphor idle section returns and re-registers its search anchors.
        QVERIFY(QMetaObject::invokeMethod(tabSlot, "selectTab", Q_RETURN_ARG(bool, selected),
                                          Q_ARG(QString, QStringLiteral("lambent:battery"))));
        QVERIFY(selected);
        fakeSession.idleClaimed = false;
        sessionCtrl.refreshStatus();
        QTRY_VERIFY(!sessionCtrl.idleTimesInShell());

        QVERIFY(QMetaObject::invokeMethod(pageObj.get(), "revealAnchor",
                                          Q_ARG(QVariant, QStringLiteral("idleLockTimeout"))));
        QCOMPARE(pageObj->property("_pendingRevealAnchor").toString(), QString());
        QCOMPARE(tabSlot->property("currentTabId").toString(), QStringLiteral("session"));
        QCOMPARE(idleSection->isVisible(), true);
        QCOMPARE(idleLockSlotContainer->isVisible(), false);
    }

    void sessionPageIdleTimesAndLockProgram()
    {
        QTest::failOnWarning(QRegularExpression(QStringLiteral("\\.qml:\\d+")));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("config.json"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(R"({"session": {"idleDpmsTimeoutSec": 36000}})");
        file.close();
        PhosphorConfigStore store(path);
        SessionPageController sessionCtrl(QStringLiteral("phosphor:session"), &store, nullptr);
        PhosphorControl::ApplicationController app;

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("testController"), &sessionCtrl);
        engine.rootContext()->setContextProperty(QStringLiteral("testApp"), &app);

        QQmlComponent component(&engine);
        component.setData(R"(
            import QtQuick
            import org.phosphor.compositor.controlmodule

            Window {
                width: 800
                height: 600
                visible: true

                SessionPage {
                    objectName: "testSessionPage"
                    anchors.fill: parent
                    controller: testController
                    settingsApp: testApp
                }
            }
        )",
                          QUrl(QStringLiteral("inline-session-focus.qml")));
        QVERIFY2(!component.isError(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> winObj(component.create());
        QVERIFY2(winObj, qPrintable(component.errorString()));
        auto* const win = qobject_cast<QQuickWindow*>(winObj.get());
        QVERIFY(win != nullptr);
        QVERIFY(QTest::qWaitForWindowExposed(win, 3000));
        const auto item = [win](const char* name) {
            return findQuickItemByObjectName(win, QLatin1String(name));
        };
        const auto isModified = [&item](const char* row) {
            return item(row)->property("modified").toBool();
        };

        // The times are minutes, and "Never" is no time.
        QTRY_VERIFY(item("idleLockTimeoutControl") != nullptr);
        QQuickItem* const lockTime = item("idleLockTimeoutControl");
        const auto shownText = [lockTime] {
            QVariant text;
            QMetaObject::invokeMethod(lockTime, "_text", Q_RETURN_ARG(QVariant, text),
                                      Q_ARG(QVariant, lockTime->property("value")));
            return text.toString() + QLatin1Char('|') + lockTime->property("suffix").toString();
        };
        QCOMPARE(lockTime->property("from").toReal(), 0.0);
        QCOMPARE(lockTime->property("to").toReal(), 240.0);
        QCOMPARE(lockTime->property("value").toReal(), 5.0);
        QCOMPARE(shownText(), QStringLiteral("5|min"));
        QVERIFY(!isModified("idleLockTimeoutRow"));
        lockTime->setProperty("value", 12.0);
        QVERIFY(QMetaObject::invokeMethod(lockTime, "moved"));
        QCOMPARE(sessionCtrl.idleLockTimeoutSec(), 720);
        QVERIFY(isModified("idleLockTimeoutRow"));
        lockTime->setProperty("value", 0.0);
        QVERIFY(QMetaObject::invokeMethod(lockTime, "moved"));
        QCOMPARE(sessionCtrl.idleLockTimeoutSec(), 0);
        QVERIFY(shownText().startsWith(QLatin1String("Never|")));

        // Seconds that are no whole minutes and a time above the range stay as they are in the file.
        sessionCtrl.setIdleLockTimeoutSec(90);
        QCOMPARE(lockTime->property("value").toReal(), 1.5);
        QCOMPARE(shownText(), QStringLiteral("90|s"));
        sessionCtrl.setIdleLockTimeoutSec(36000);
        QCOMPARE(lockTime->property("value").toReal(), 600.0);
        QCOMPARE(sessionCtrl.idleLockTimeoutSec(), 36000);
        QVERIFY(QMetaObject::invokeMethod(item("idleLockTimeoutRow"), "reset"));
        QCOMPARE(sessionCtrl.idleLockTimeoutSec(), 300);
        QCOMPARE(lockTime->property("value").toReal(), 5.0);

        QQuickItem* const screensTime = item("idleDpmsTimeoutControl");
        QVERIFY(screensTime);
        // The page opened with a time above the range.
        QCOMPARE(screensTime->property("value").toReal(), 600.0);
        QCOMPARE(screensTime->property("to").toReal(), 600.0);
        QVERIFY(!sessionCtrl.isDirty());
        screensTime->setProperty("value", 20.0);
        QVERIFY(QMetaObject::invokeMethod(screensTime, "moved"));
        QCOMPARE(sessionCtrl.idleDpmsTimeoutSec(), 1200);
        QVERIFY(QMetaObject::invokeMethod(item("idleDpmsTimeoutRow"), "reset"));
        QCOMPARE(sessionCtrl.idleDpmsTimeoutSec(), 600);
        sessionCtrl.discard();

        // The lock program is the desktop shell or a command.
        QQuickItem* const programs = item("ownValueOptions");
        QQuickItem* const field = item("ownValueField");
        QVERIFY(programs && field);
        QCOMPARE(programs->property("displayText").toString(), QStringLiteral("Desktop shell"));
        QVERIFY(!field->isVisible());
        QVERIFY(QMetaObject::invokeMethod(programs, "activated", Q_ARG(int, 1)));
        QVERIFY(field->isVisible());
        QTRY_VERIFY(field->hasActiveFocus());
        const auto type = [win](const QByteArray& text) {
            for (const char character : text) {
                QTest::keyClick(win, character);
            }
        };
        type("\"\"");
        QCOMPARE(field->property("errorText").toString(), QStringLiteral("Enter a command"));
        QVERIFY(!sessionCtrl.isDirty());
        QTest::keyClick(win, Qt::Key_Backspace);
        QTest::keyClick(win, Qt::Key_Backspace);
        type("swaylock -f");
        QCOMPARE(sessionCtrl.lockCommand(), QStringLiteral("swaylock -f"));
        QCOMPARE(field->property("text").toString(), QStringLiteral("swaylock -f"));
        QVERIFY(isModified("lockCommandRow"));
        QCOMPARE(programs->property("displayText").toString(), QStringLiteral("Command…"));
        item("lockBeforeSleepControl")->forceActiveFocus();
        sessionCtrl.discard();
        QCOMPARE(programs->property("displayText").toString(), QStringLiteral("Desktop shell"));
        QVERIFY(!field->isVisible());
        sessionCtrl.setLockCommand(QStringLiteral("swaylock"));
        QVERIFY(QMetaObject::invokeMethod(programs, "activated", Q_ARG(int, 0)));
        QCOMPARE(sessionCtrl.lockCommand(), QStringLiteral("lambentctl call lock.lock"));
        QVERIFY(!sessionCtrl.isDirty());

        // With no connection to Phosphor nothing can lock now.
        QCOMPARE(item("lockNowButton")->isEnabled(), false);

        // The controls stay inside of their row in a narrow window.
        sessionCtrl.setLockCommand(QStringLiteral("swaylock"));
        win->resize(420, 600);
        QQuickItem* const page = item("testSessionPage");
        QTRY_VERIFY(page->width() <= 420.0);
        QQuickItem* const row = item("lockCommandRow");
        QTRY_VERIFY(field->mapToItem(row, QPointF(0, 0)).x() >= 0.0);
        QVERIFY(row->width() <= 420.0);
    }

    void renderVisualVerificationScreenshots()
    {
        QString outDir = qEnvironmentVariable("PHOSPHOR_SESSION_SHOT_DIR");
        if (outDir.isEmpty()) {
            outDir = qEnvironmentVariable("PHOSPHOR_EXT_SCREENSHOT_DIR");
        }
        if (outDir.isEmpty()) {
            outDir = qEnvironmentVariable("PHOSPHOR_EXT_SHOT_DIR");
        }
        if (outDir.isEmpty()) {
            QSKIP("PHOSPHOR_SESSION_SHOT_DIR / PHOSPHOR_EXT_SCREENSHOT_DIR / PHOSPHOR_EXT_SHOT_DIR not set");
        }
        QVERIFY(QDir().mkpath(outDir));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        SessionPageController standaloneCtrl(QStringLiteral("phosphor:session"), &store, nullptr);

        const QString socketPath = dir.filePath(QStringLiteral("phosphor-shot.sock"));
        FakeSessionTarget fakeSession;
        fakeSession.idleClaimed = true;
        PhosphorIpc::IpcRouter router;
        QVERIFY(router.registerTarget(QStringLiteral("session"), &fakeSession));
        QVERIFY(router.start(socketPath));
        PhosphorIpcBridge ipc(socketPath);
        ipc.start();
        QTRY_VERIFY(ipc.isConnected());

        SessionPageController claimedCtrl(QStringLiteral("phosphor:session"), &store, &ipc);
        QTRY_VERIFY(claimedCtrl.idleTimesInShell());

        NightLightScreensDomain nlDomain(&store, nullptr);
        nlDomain.setConnectedOutputs({
            QVariantMap{{QStringLiteral("name"), QStringLiteral("DP-1")}, {QStringLiteral("nightLight"), true}},
            QVariantMap{{QStringLiteral("name"), QStringLiteral("DP-2")}, {QStringLiteral("nightLight"), false}},
            QVariantMap{{QStringLiteral("name"), QStringLiteral("HDMI-A-1")}, {QStringLiteral("nightLight"), true}},
        });

        // Mock "When idle" section for `phosphor:session` / `idle-lock` v1.
        const QString mockWhenIdlePath = dir.filePath(QStringLiteral("ShotWhenIdleSection.qml"));
        {
            QFile f(mockWhenIdlePath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(R"(
                import QtQuick
                import Phosphor.Design
                import Phosphor.Style as Style

                SettingSection {
                    required property QtObject domain
                    width: parent ? parent.width : Metrics.pageWidth
                    text: "When idle"
                    SettingGroup {
                        width: parent.width
                        SettingRow {
                            text: "Dim screens"
                            Style.SpinBox { from: 0; to: 240; value: 5; suffix: "min" }
                        }
                        SettingRow {
                            text: "Lock screen"
                            Style.SpinBox { from: 0; to: 240; value: 5; suffix: "min" }
                        }
                        SettingRow {
                            text: "Turn off screens"
                            Style.SpinBox { from: 0; to: 240; value: 10; suffix: "min" }
                        }
                        SettingRow {
                            text: "Suspend"
                            Style.SpinBox { from: 0; to: 240; value: 15; suffix: "min" }
                        }
                    }
                }
            )");
        }
        // Mock "Battery" tab for `phosphor:session` / `tabs` v1.
        const QString mockBatteryPath = dir.filePath(QStringLiteral("ShotBatteryTab.qml"));
        {
            QFile f(mockBatteryPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("import QtQuick\nItem { required property QtObject domain; implicitHeight: 40 }\n");
        }

        PhosphorControl::ApplicationController standaloneApp;
        PhosphorControl::ApplicationController extApp;
        MockTabDomain idleDomain;
        MockTabDomain batteryDomain;
        QObject providerOwner;
        const auto clearProvider = qScopeGuard([&] {
            extApp.clearExtensionProvider(&providerOwner);
        });
        QVERIFY(extApp.setExtensionProvider(&providerOwner, [&](const QString& pageId, const QString& slot) {
            if (pageId != QLatin1String("phosphor:session")) {
                return QVariantList{};
            }
            if (slot == QLatin1String("idle-lock")) {
                return QVariantList{
                    QVariantMap{
                        {QStringLiteral("id"), QStringLiteral("lambent:whenIdle")},
                        {QStringLiteral("moduleId"), QStringLiteral("lambent")},
                        {QStringLiteral("moduleName"), QStringLiteral("Lambent")},
                        {QStringLiteral("name"), QStringLiteral("When idle")},
                        {QStringLiteral("icon"), QString()},
                        {QStringLiteral("order"), 10},
                        {QStringLiteral("modulePageId"), QStringLiteral("lambent:idle")},
                        {QStringLiteral("qmlSource"), QUrl::fromLocalFile(mockWhenIdlePath)},
                        {QStringLiteral("domain"), QVariant::fromValue<QObject*>(&idleDomain)},
                    },
                };
            }
            if (slot == QLatin1String("tabs")) {
                return QVariantList{
                    QVariantMap{
                        {QStringLiteral("id"), QStringLiteral("lambent:battery")},
                        {QStringLiteral("moduleId"), QStringLiteral("lambent")},
                        {QStringLiteral("moduleName"), QStringLiteral("Lambent")},
                        {QStringLiteral("name"), QStringLiteral("Battery")},
                        {QStringLiteral("icon"), QString()},
                        {QStringLiteral("order"), 1},
                        {QStringLiteral("modulePageId"), QStringLiteral("lambent:idle")},
                        {QStringLiteral("qmlSource"), QUrl::fromLocalFile(mockBatteryPath)},
                        {QStringLiteral("domain"), QVariant::fromValue<QObject*>(&batteryDomain)},
                    },
                };
            }
            return QVariantList{};
        }));

        const auto renderSessionPage = [&](SessionPageController* ctrl, PhosphorControl::ApplicationController* appPtr,
                                           const QString& schemeName, int height, const QString& filename) {
            QQmlEngine engine;
            engine.rootContext()->setContextProperty(QStringLiteral("shotController"), ctrl);
            engine.rootContext()->setContextProperty(QStringLiteral("shotApp"), appPtr);
            engine.rootContext()->setContextProperty(QStringLiteral("shotScheme"), schemeName);
            engine.rootContext()->setContextProperty(QStringLiteral("shotHeight"), height);

            QQmlComponent comp(&engine);
            comp.setData(R"(
                import QtQuick
                import Phosphor.Design
                import org.phosphor.compositor.controlmodule

                Window {
                    width: 720
                    height: shotHeight
                    color: Theme.surface

                    Component.onCompleted: {
                        Theme.followDesktop = false;
                        Theme.scheme = shotScheme;
                        Motion.reduced = true;
                    }

                    SessionPage {
                        anchors.fill: parent
                        anchors.margins: Metrics.pageMargin
                        controller: shotController
                        settingsApp: shotApp
                    }
                }
            )",
                         QUrl(QStringLiteral("shot-session.qml")));
            QVERIFY2(!comp.isError(), qPrintable(comp.errorString()));
            std::unique_ptr<QObject> obj(comp.create());
            QVERIFY2(obj, qPrintable(comp.errorString()));
            auto* const win = qobject_cast<QQuickWindow*>(obj.get());
            QVERIFY(win != nullptr);
            QVERIFY(renderItemToPng(win, outDir + QLatin1Char('/') + filename));
        };

        const auto renderScheme = [&](const QString& schemeName) {
            // 1. Standalone Phosphor SessionPage (no shell claim -> fallback idle section + Lock)
            renderSessionPage(&standaloneCtrl, &standaloneApp, schemeName, 480,
                              QStringLiteral("session-standalone-") + schemeName + QStringLiteral(".png"));
            if (QTest::currentTestFailed()) {
                return;
            }

            // 2. SessionPage with shell extensions (the "Battery" tab, mock "When idle" + Lock)
            renderSessionPage(&claimedCtrl, &extApp, schemeName, 640,
                              QStringLiteral("session-with-extensions-") + schemeName + QStringLiteral(".png"));
            if (QTest::currentTestFailed()) {
                return;
            }

            // 3. NightLightScreensExtension screenshot (inside a SettingGroup as hosted by Lambent)
            {
                QQmlEngine engine;
                engine.rootContext()->setContextProperty(QStringLiteral("shotDomain"), &nlDomain);
                engine.rootContext()->setContextProperty(QStringLiteral("shotApp"), &extApp);
                engine.rootContext()->setContextProperty(QStringLiteral("shotScheme"), schemeName);

                QQmlComponent comp(&engine);
                comp.setData(R"(
                    import QtQuick
                    import Phosphor.Design
                    import Phosphor.Settings
                    import org.phosphor.compositor.controlmodule

                    Window {
                        width: 720
                        height: 360
                        color: Theme.surface

                        Component.onCompleted: {
                            Theme.followDesktop = false;
                            Theme.scheme = shotScheme;
                            Motion.reduced = true;
                        }

                        SettingSection {
                            x: Metrics.pageMargin
                            y: Metrics.pageMargin
                            width: parent.width - 2 * Metrics.pageMargin
                            text: "Night light"

                            SettingGroup {
                                width: parent.width

                                ExtensionFrame {
                                    width: parent.width
                                    extensionId: "phosphor:nightLightScreens"
                                    moduleName: "Phosphor"
                                    modulePageId: ""
                                    qmlSource: "qrc:/qt/qml/org/phosphor/compositor/controlmodule/qml/NightLightScreensExtension.qml"
                                    domain: shotDomain
                                    failed: false
                                    moduleFailed: false
                                    disabledAfterCrash: false
                                    error: ""
                                    settingsApp: shotApp
                                    showCaption: false
                                }
                            }
                        }
                    }
                )",
                             QUrl(QStringLiteral("shot-nl.qml")));
                QVERIFY2(!comp.isError(), qPrintable(comp.errorString()));
                std::unique_ptr<QObject> obj(comp.create());
                QVERIFY2(obj, qPrintable(comp.errorString()));
                auto* const win = qobject_cast<QQuickWindow*>(obj.get());
                QVERIFY(win != nullptr);
                QVERIFY(renderItemToPng(
                    win, outDir + QStringLiteral("/night-light-screens-") + schemeName + QStringLiteral(".png")));
            }
        };

        renderScheme(QStringLiteral("dark"));
        if (QTest::currentTestFailed()) {
            return;
        }
        renderScheme(QStringLiteral("light"));
    }
};

QTEST_MAIN(TestPhase14ControlModuleExtensions)
#include "test_phase14_control_module_extensions.moc"
