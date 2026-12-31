// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <nightlightscreensdomain.h>
#include <outputspagecontroller.h>
#include <phosphorconfigstore.h>
#include <phosphoripcbridge.h>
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
    QTest::qWait(80);
    const QImage shot = window->grabWindow();
    if (shot.isNull()) {
        return false;
    }
    return shot.save(path);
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

        // Request 2: session / idle-lock v1 and tabs v1 extension points + preserved anchors
        QCOMPARE(meta.slotVersion(QStringLiteral("session"), QStringLiteral("idle-lock")), 1);
        QCOMPARE(meta.slotVersion(QStringLiteral("session"), QStringLiteral("tabs")), 1);
        const PhosphorControl::ModulePageMetadata* const sessionPage = meta.page(QStringLiteral("session"));
        QVERIFY(sessionPage != nullptr);
        QCOMPARE(sessionPage->anchors,
                 (QStringList{QStringLiteral("lockCommand"), QStringLiteral("lockBeforeSleep"),
                              QStringLiteral("idleLockTimeout"), QStringLiteral("idleDpmsTimeout")}));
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

    void outputsPageControllerReloadsSilentlyAfterNightLightApply()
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

        OutputsPageController outputsCtrl(QStringLiteral("phosphor:outputs"), &store, nullptr);
        NightLightScreensDomain nlDomain(&store, nullptr);
        nlDomain.setConnectedOutputs({
            QVariantMap{{QStringLiteral("name"), QStringLiteral("DP-1")}, {QStringLiteral("nightLight"), true}},
        });

        QSignalSpy valuesSpy(&outputsCtrl, &OutputsPageController::valuesChanged);
        QSignalSpy discardSpy(&outputsCtrl, &PhosphorControl::StagingDomain::discardResult);

        nlDomain.setScreenNightLight(QStringLiteral("DP-1"), false);
        nlDomain.apply();

        // OutputsPageController silently reloaded without emitting discardResult.
        QCOMPARE(valuesSpy.count(), 1);
        QCOMPARE(discardSpy.count(), 0);
        QVERIFY(!outputsCtrl.isDirty());
        QCOMPARE(outputsCtrl.savedOutputs().size(), 1);
        QCOMPARE(outputsCtrl.savedOutputs().at(0).toMap().value(QLatin1String("nightLight")).toBool(), false);

        // Removing the entry updated by NightLightScreensDomain::apply() must succeed cleanly on disk.
        QVERIFY(outputsCtrl.removeSavedOutput(0));
        QVERIFY(outputsCtrl.isDirty());
        outputsCtrl.apply();
        QVERIFY(!outputsCtrl.isDirty());
        QVERIFY(readConfigRoot(store).value(QLatin1String("outputs")).toArray().isEmpty());

        // When OutputsPageController is dirty, a NightLightScreensDomain write must NOT clobber staged edits.
        outputsCtrl.setHdr(true);
        QVERIFY(outputsCtrl.isDirty());
        nlDomain.setScreenNightLight(QStringLiteral("DP-1"), false);
        nlDomain.apply();
        QVERIFY(outputsCtrl.isDirty());
        QCOMPARE(outputsCtrl.hdr(), true);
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
                    modulePageId: "phosphor:outputs"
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

        // No external tabs: tab bar is hidden, single built-in "Idle and lock" tab active.
        QTRY_COMPARE(tabSlot->property("shownCount").toInt(), 1);
        QCOMPARE(tabSlot->property("tabBarVisible").toBool(), false);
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
        QTRY_VERIFY(findQuickItemByObjectName(pageObj.get(), QStringLiteral("sessionLockCommandRow")) != nullptr);
        QVERIFY(findQuickItemByObjectName(pageObj.get(), QStringLiteral("sessionLockBeforeSleepRow")) != nullptr);
        QVERIFY(findQuickItemByObjectName(pageObj.get(), QStringLiteral("sessionIdleLockRow")) != nullptr);
        QVERIFY(findQuickItemByObjectName(pageObj.get(), QStringLiteral("sessionIdleDpmsRow")) != nullptr);

        for (const QString& anchor : {QStringLiteral("lockCommand"), QStringLiteral("lockBeforeSleep"),
                                      QStringLiteral("idleLockTimeout"), QStringLiteral("idleDpmsTimeout")}) {
            QVERIFY(QMetaObject::invokeMethod(pageObj.get(), "revealAnchor", Q_ARG(QVariant, anchor)));
            QCOMPARE(pageObj->property("_pendingRevealAnchor").toString(), QString());
        }

        // Verify controls bind to controller.
        auto* const sleepSwitch =
            findQuickItemByObjectName(pageObj.get(), QStringLiteral("sessionLockBeforeSleepSwitch"));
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
                        {QStringLiteral("order"), 20},
                        {QStringLiteral("modulePageId"), QStringLiteral("lambent:idle")},
                        {QStringLiteral("qmlSource"), QUrl::fromLocalFile(mockBatteryPath)},
                        {QStringLiteral("domain"), QVariant::fromValue<QObject*>(&batteryDomain)},
                    },
                };
            }
            return QVariantList{};
        }));
        app.notifyExtensionsChanged(QStringLiteral("phosphor:session"));

        // Tab bar now shows "Idle and lock" + "Battery".
        QTRY_COMPARE(tabSlot->property("shownCount").toInt(), 2);
        QCOMPARE(tabSlot->property("tabBarVisible").toBool(), true);
        QCOMPARE(tabSlot->property("extensionCount").toInt(), 1);

        // While idleClaimed is false, the `idle-lock` slot loads its extension frame, but its container stays hidden
        // so only Phosphor's fallback "When idle" section is shown.
        QTRY_COMPARE(idleLockSlot->property("shownCount").toInt(), 1);
        QTRY_VERIFY(findQuickItemByObjectName(idleLockSlot, QStringLiteral("mockWhenIdleDimRow")) != nullptr);
        QCOMPARE(idleLockSlotContainer->isVisible(), false);
        QCOMPARE(idleSection->isVisible(), true);
        QVERIFY(tabColumn->childItems().indexOf(idleLockSlotContainer) < tabColumn->childItems().indexOf(lockSection));

        // Claim idle in shell: fallback Phosphor idle section hides, its search anchors unregister, and the `idle-lock`
        // extension container becomes visible.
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

        // Hidden fallback idle anchors are unregistered while idleTimesInShell is true.
        for (const QString& anchor : {QStringLiteral("idleLockTimeout"), QStringLiteral("idleDpmsTimeout")}) {
            QVERIFY(QMetaObject::invokeMethod(pageObj.get(), "revealAnchor", Q_ARG(QVariant, anchor)));
            QCOMPARE(pageObj->property("_pendingRevealAnchor").toString(), anchor);
            QCOMPARE(tabSlot->property("currentTabId").toString(), QStringLiteral("lambent:battery"));
        }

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

    void sessionPageLayoutTimeoutSpinBoxAndFocusedReset()
    {
        QTest::failOnWarning(QRegularExpression(QStringLiteral("\\.qml:\\d+")));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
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
                id: win
                width: 800
                height: 600
                visible: true

                SessionPage {
                    id: page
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
        win->show();
        QVERIFY(QTest::qWaitForWindowExposed(win, 3000));

        auto* const page = findQuickItemByObjectName(win, QStringLiteral("testSessionPage"));
        auto* const contentColumn = findQuickItemByObjectName(win, QStringLiteral("sessionContentColumn"));
        QVERIFY(page != nullptr);
        QVERIFY(contentColumn != nullptr);

        // Symmetric horizontal margins with pageMargin == 0.
        QCOMPARE(page->property("pageMargin").toReal(), 0.0);
        const qreal leftMargin = contentColumn->x();
        const qreal rightMargin = page->width() - (contentColumn->x() + contentColumn->width());
        QVERIFY2(std::abs(leftMargin - rightMargin) <= 1.0,
                 qPrintable(QStringLiteral("Asymmetric margins: left=%1 right=%2").arg(leftMargin).arg(rightMargin)));

        QTRY_VERIFY(findQuickItemByObjectName(win, QStringLiteral("sessionIdleLockSpin")) != nullptr);
        auto* const idleSection = findQuickItemByObjectName(win, QStringLiteral("sessionIdleTimeoutsSection"));
        auto* const lockSection = findQuickItemByObjectName(win, QStringLiteral("sessionLockSection"));
        QVERIFY(idleSection != nullptr);
        QVERIFY(lockSection != nullptr);
        QTRY_VERIFY(idleSection->y() < lockSection->y());

        auto* const lockSpin = findQuickItemByObjectName(win, QStringLiteral("sessionIdleLockSpin"));
        auto* const dpmsSpin = findQuickItemByObjectName(win, QStringLiteral("sessionIdleDpmsSpin"));
        auto* const lockField = findQuickItemByObjectName(win, QStringLiteral("sessionLockCommandField"));
        auto* const lockRow = findQuickItemByObjectName(win, QStringLiteral("sessionLockCommandRow"));
        QVERIFY(lockSpin != nullptr);
        QVERIFY(dpmsSpin != nullptr);
        QVERIFY(lockField != nullptr);
        QVERIFY(lockRow != nullptr);

        auto* const lockEditor = qobject_cast<QQuickItem*>(lockSpin->property("contentItem").value<QObject*>());
        QVERIFY(lockEditor != nullptr);

        // TimeoutSpinBox at 300s vs 0 ("Off"): suffix hides without shrinking width, "Off" is acceptableInput.
        QCOMPARE(lockSpin->property("value").toInt(), 300);
        QCOMPARE(lockSpin->property("suffix").toString(), QStringLiteral("s"));
        const qreal widthAt300 = lockSpin->implicitWidth();

        sessionCtrl.setIdleLockTimeoutSec(0);
        QCOMPARE(lockSpin->property("value").toInt(), 0);
        QCOMPARE(lockSpin->property("displayText").toString(), QStringLiteral("Off"));
        QCOMPARE(lockSpin->property("suffix").toString(), QString());
        QCOMPARE(lockEditor->property("text").toString(), QStringLiteral("Off"));
        QCOMPARE(lockEditor->property("acceptableInput").toBool(), true);
        QVERIFY2(std::abs(lockSpin->implicitWidth() - widthAt300) < 0.5,
                 qPrintable(QStringLiteral("SpinBox width shifted: at300=%1 at0=%2")
                                .arg(widthAt300)
                                .arg(lockSpin->implicitWidth())));

        // Invalid input "abc" keeps previous value with zero QML warnings under failOnWarning, and restores editor
        // text.
        sessionCtrl.setIdleLockTimeoutSec(300);
        sessionCtrl.discard();
        QCOMPARE(lockSpin->property("value").toInt(), 300);

        lockSpin->forceActiveFocus();
        QTRY_VERIFY(lockSpin->hasActiveFocus());

        const auto typeKeys = [&](const QByteArray& chars) {
            for (const char ch : chars) {
                QTest::keyClick(win, ch);
            }
        };

        QVERIFY(QMetaObject::invokeMethod(lockEditor, "selectAll"));
        typeKeys("abc");
        QTest::keyClick(win, Qt::Key_Return);
        QCOMPARE(lockSpin->property("value").toInt(), 300);
        QCOMPARE(lockEditor->property("text").toString(), lockSpin->property("displayText").toString());
        QCOMPARE(sessionCtrl.idleLockTimeoutSec(), 300);

        // Stepping after invalid input must keep editor.text reactively bound to displayText.
        QVERIFY(QMetaObject::invokeMethod(lockSpin, "increase"));
        QCOMPARE(lockSpin->property("value").toInt(), 330);
        QCOMPARE(lockEditor->property("text").toString(), lockSpin->property("displayText").toString());
        QVERIFY(QMetaObject::invokeMethod(lockSpin, "decrease"));
        QCOMPARE(lockSpin->property("value").toInt(), 300);
        QCOMPARE(lockEditor->property("text").toString(), lockSpin->property("displayText").toString());

        // Typing "off" commits 0 cleanly.
        QVERIFY(QMetaObject::invokeMethod(lockEditor, "selectAll"));
        typeKeys("off");
        QTest::keyClick(win, Qt::Key_Return);
        QCOMPARE(lockSpin->property("value").toInt(), 0);
        QCOMPARE(lockSpin->property("displayText").toString(), QStringLiteral("Off"));
        QCOMPARE(sessionCtrl.idleLockTimeoutSec(), 0);

        // Focused SpinBox discard: reverts value and uncommitted text immediately; losing focus does not overwrite.
        sessionCtrl.setIdleLockTimeoutSec(300);
        sessionCtrl.discard();
        lockSpin->forceActiveFocus();
        QTRY_VERIFY(lockSpin->hasActiveFocus());

        lockSpin->setProperty("value", 600);
        QVERIFY(QMetaObject::invokeMethod(lockSpin, "valueModified"));
        QCOMPARE(sessionCtrl.idleLockTimeoutSec(), 600);
        QVERIFY(sessionCtrl.isDirty());

        // Unrelated valuesChanged edits must NOT wipe or blur a focused SpinBox with uncommitted editor text.
        lockSpin->forceActiveFocus();
        QTRY_VERIFY(lockSpin->hasActiveFocus());
        lockEditor->setProperty("text", QStringLiteral("450"));
        sessionCtrl.setLockBeforeSleep(false);
        QCOMPARE(lockSpin->hasActiveFocus(), true);
        QCOMPARE(lockEditor->property("text").toString(), QStringLiteral("450"));
        QCOMPARE(lockSpin->property("value").toInt(), 600);

        // Failed discardResult(false) must NOT wipe or blur the focused SpinBox either.
        Q_EMIT sessionCtrl.discardResult(false, QStringLiteral("Simulated failure"));
        QCOMPARE(lockSpin->hasActiveFocus(), true);
        QCOMPARE(lockEditor->property("text").toString(), QStringLiteral("450"));

        // Successful discard restores uncommitted text and blurs the focused SpinBox.
        sessionCtrl.discard();
        QCOMPARE(lockSpin->property("value").toInt(), 300);
        QCOMPARE(lockEditor->property("text").toString(), lockSpin->property("displayText").toString());
        QCOMPARE(lockSpin->hasActiveFocus(), false);

        // Also leave uncommitted text in the focused editor after modifying value before discard.
        lockSpin->forceActiveFocus();
        QTRY_VERIFY(lockSpin->hasActiveFocus());
        lockSpin->setProperty("value", 600);
        QVERIFY(QMetaObject::invokeMethod(lockSpin, "valueModified"));
        QCOMPARE(sessionCtrl.idleLockTimeoutSec(), 600);
        QVERIFY(sessionCtrl.isDirty());
        lockEditor->setProperty("text", QStringLiteral("999"));
        sessionCtrl.discard();
        QCOMPARE(lockSpin->property("value").toInt(), 300);
        QCOMPARE(lockEditor->property("text").toString(), lockSpin->property("displayText").toString());
        QCOMPARE(lockSpin->hasActiveFocus(), false);

        // Stepping after discard must keep editor.text reactively bound to displayText.
        QVERIFY(QMetaObject::invokeMethod(lockSpin, "increase"));
        QCOMPARE(lockSpin->property("value").toInt(), 330);
        QCOMPARE(lockEditor->property("text").toString(), lockSpin->property("displayText").toString());
        QVERIFY(QMetaObject::invokeMethod(lockSpin, "decrease"));
        QCOMPARE(lockSpin->property("value").toInt(), 300);
        QCOMPARE(lockEditor->property("text").toString(), lockSpin->property("displayText").toString());
        sessionCtrl.discard();

        // Move focus away -> must NOT overwrite the discarded value with stale text.
        lockField->forceActiveFocus();
        QTRY_VERIFY(lockField->hasActiveFocus());
        QCOMPARE(sessionCtrl.idleLockTimeoutSec(), 300);
        QVERIFY(!sessionCtrl.isDirty());

        // Focused SpinBox resetToDefaults while focused.
        lockSpin->forceActiveFocus();
        QTRY_VERIFY(lockSpin->hasActiveFocus());
        lockSpin->setProperty("value", 480);
        QVERIFY(QMetaObject::invokeMethod(lockSpin, "valueModified"));
        QCOMPARE(sessionCtrl.idleLockTimeoutSec(), 480);
        QCOMPARE(lockEditor->property("text").toString(), QStringLiteral("480"));
        sessionCtrl.resetToDefaults();
        QCOMPARE(lockSpin->property("value").toInt(), 300);
        QCOMPARE(lockEditor->property("text").toString(), lockSpin->property("displayText").toString());

        // Focused lockCommandField discard (both modified command and cleared empty text).
        lockField->forceActiveFocus();
        QTRY_VERIFY(lockField->hasActiveFocus());
        lockField->setProperty("text", QStringLiteral("swaylock -f"));
        QVERIFY(QMetaObject::invokeMethod(lockField, "textEdited"));
        QCOMPARE(sessionCtrl.lockCommand(), QStringLiteral("swaylock -f"));
        sessionCtrl.discard();
        QCOMPARE(lockField->property("text").toString(), QStringLiteral("lambentctl call lock.lock"));
        QCOMPARE(lockField->hasActiveFocus(), false);

        // Empty text is ignored by controller (valuesChanged not emitted), so discardResult must still restore field.
        lockField->forceActiveFocus();
        QTRY_VERIFY(lockField->hasActiveFocus());
        lockField->setProperty("text", QString());
        QVERIFY(QMetaObject::invokeMethod(lockField, "textEdited"));
        QCOMPARE(lockField->property("text").toString(), QString());
        sessionCtrl.discard();
        QCOMPARE(lockField->property("text").toString(), QStringLiteral("lambentctl call lock.lock"));
        QCOMPARE(lockField->hasActiveFocus(), false);

        // Responsive lockCommandField width stays clamped to [120, 240] at narrow widths.
        win->resize(420, 600);
        QTRY_VERIFY(page->width() <= 420.0);
        QVERIFY(lockField->width() >= 120.0 && lockField->width() <= 240.0);
        QVERIFY(lockField->width() < lockRow->width());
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
                        {QStringLiteral("order"), 20},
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
            // 1. Standalone Phosphor SessionPage (no shell claim -> fallback idle section + Lock, hidden tab bar)
            renderSessionPage(&standaloneCtrl, &standaloneApp, schemeName, 480,
                              QStringLiteral("session-standalone-") + schemeName + QStringLiteral(".png"));
            if (QTest::currentTestFailed()) {
                return;
            }

            // 2. SessionPage with shell extensions ("Idle and lock" + "Battery" tabs, mock "When idle" + Lock)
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
                                    modulePageId: "phosphor:outputs"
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
