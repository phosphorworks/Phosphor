// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The tabs and sections of the settings module that show on pages of the placement module, without that module.
// test_phase14_control_module_placement loads both modules.

#include <phosphorconfigstore.h>
#include <phosphoripcbridge.h>
#include <screensdomain.h>
#include <shareddomain.h>

#include "ControlModulePage.h"

#include <PhosphorControl/ApplicationController.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonObject>
#include <QQuickItem>
#include <QQuickStyle>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/QQmlExtensionPlugin>

#include <cmath>
#include <memory>

Q_IMPORT_QML_PLUGIN(Phosphor_DesignPlugin)
Q_IMPORT_QML_PLUGIN(Phosphor_SettingsPlugin)
Q_IMPORT_QML_PLUGIN(Phosphor_StylePlugin)
Q_IMPORT_QML_PLUGIN(org_phosphor_controlPlugin)
Q_IMPORT_QML_PLUGIN(org_phosphor_compositor_controlmodulePlugin)

using namespace Phosphor::ControlModule;

namespace {

/// Two screens as the story of the page Screens has them
QVariantList storyScreens()
{
    const auto mode = [](int width, int height, int milliHz, bool preferred = false) {
        return QVariantMap{{QStringLiteral("width"), width},
                           {QStringLiteral("height"), height},
                           {QStringLiteral("refreshMilliHz"), milliHz},
                           {QStringLiteral("preferred"), preferred}};
    };
    const auto screen = [](const char* name, const char* model, int x, int y, int width, int height, double scale,
                           int milliHz, bool primary, const QVariantList& modes) {
        return QVariantMap{{QStringLiteral("name"), QString::fromLatin1(name)},
                           {QStringLiteral("make"), QStringLiteral("Acme")},
                           {QStringLiteral("model"), QString::fromLatin1(model)},
                           {QStringLiteral("serial"), QString()},
                           {QStringLiteral("enabled"), true},
                           {QStringLiteral("primary"), primary},
                           {QStringLiteral("x"), x},
                           {QStringLiteral("y"), y},
                           {QStringLiteral("width"), static_cast<int>(std::lround(width / scale))},
                           {QStringLiteral("height"), static_cast<int>(std::lround(height / scale))},
                           {QStringLiteral("pixelWidth"), width},
                           {QStringLiteral("pixelHeight"), height},
                           {QStringLiteral("refreshMilliHz"), milliHz},
                           {QStringLiteral("scale"), scale},
                           {QStringLiteral("transform"), QStringLiteral("normal")},
                           {QStringLiteral("mirrorOf"), QString()},
                           {QStringLiteral("hdrCapable"), primary},
                           {QStringLiteral("modes"), modes}};
    };
    return {screen("DP-1", "M27", 0, 0, 2560, 1440, 1.0, 144000, true,
                   {mode(2560, 1440, 144000, true), mode(2560, 1440, 60000), mode(1920, 1080, 60000)}),
            screen("HDMI-A-1", "M24", 2560, 200, 1920, 1080, 1.0, 60000, false,
                   {mode(1920, 1080, 60000, true), mode(1280, 720, 60000)})};
}

class MockOutputs final : public QObject
{
    Q_OBJECT

public:
    QVariantList outputList = storyScreens();
    int confirms = 0;

    Q_INVOKABLE QVariantList list() const
    {
        return outputList;
    }

    Q_INVOKABLE QVariantMap configure(const QVariantList& changes, bool test, bool persist, int revertAfter)
    {
        Q_UNUSED(changes)
        Q_UNUSED(test)
        Q_UNUSED(persist)
        return {{QStringLiteral("applied"), true}, {QStringLiteral("revertsInSeconds"), revertAfter}};
    }

    Q_INVOKABLE bool confirm()
    {
        ++confirms;
        return true;
    }

Q_SIGNALS:
    void outputAdded();
    void outputChanged();
    void outputRemoved();
    void configurationReverted();
    void profileChanged();
};

class MockConfig final : public QObject
{
    Q_OBJECT

Q_SIGNALS:
    void reloaded();
    void changed();
};

/// A connection to a Phosphor that only has the screens
struct MockPhosphor
{
    QTemporaryDir dir;
    PhosphorIpc::IpcRouter router;
    MockOutputs outputs;
    MockConfig config;
    std::unique_ptr<PhosphorIpcBridge> bridge;

    bool start()
    {
        const QString socket = dir.filePath(QStringLiteral("p.sock"));
        if (!dir.isValid() || !router.registerTarget(QStringLiteral("outputs"), &outputs)
            || !router.registerTarget(QStringLiteral("config"), &config) || !router.start(socket)) {
            return false;
        }
        bridge = std::make_unique<PhosphorIpcBridge>(socket);
        bridge->start();
        return QTest::qWaitFor([this] {
            return bridge->isConnected();
        });
    }

    ~MockPhosphor()
    {
        if (bridge) {
            bridge->stop();
        }
        router.stop();
    }
};

QVariantMap screenOf(const ScreensDomain& screens, const char* name)
{
    for (const QVariant& screen : screens.screens()) {
        if (screen.toMap().value(QLatin1String("name")).toString() == QLatin1String(name)) {
            return screen.toMap();
        }
    }
    return {};
}

} // namespace

class TestPhase14ControlModuleTabs final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init()
    {
        QTest::failOnWarning(QRegularExpression(QStringLiteral(".")));
    }

    void sourcePurity()
    {
        const QDir folder(QStringLiteral(PHOSPHOR_CONTROL_MODULE_QML_DIR));
        const QRegularExpression color(QStringLiteral(R"("#[0-9A-Fa-f]{3,8}")"));
        for (const QString& name : {QStringLiteral("ExtensionPage.qml"), QStringLiteral("KeepSettingsDialog.qml"),
                                    QStringLiteral("NameField.qml"), QStringLiteral("ScreenArrangement.qml"),
                                    QStringLiteral("ScreensArrangeTab.qml"), QStringLiteral("ScreensColorTab.qml")}) {
            QFile file(folder.filePath(name));
            QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(name));
            const QString text = QString::fromUtf8(file.readAll());
            QVERIFY2(text.contains(QLatin1String("pragma ComponentBehavior: Bound")), qPrintable(name));
            for (const QLatin1StringView word :
                 {QLatin1StringView("Kirigami"), QLatin1StringView("QtQuick.Controls")}) {
                QVERIFY2(!text.contains(word, Qt::CaseInsensitive), qPrintable(name + QLatin1Char(' ') + word));
            }
            QVERIFY2(!color.match(text).hasMatch(), qPrintable(name));
        }
    }

    void screensArrangeTab()
    {
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        QString error;
        QVERIFY(store.writeSectionArray(QStringLiteral("outputs"),
                                        {QJsonObject{{QStringLiteral("make"), QStringLiteral("Acme")},
                                                     {QStringLiteral("model"), QStringLiteral("TV")}}},
                                        error));
        ScreensDomain screens(&store, nullptr);
        screens.setConnectedScreens(storyScreens());
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.loadExtension(QStringLiteral("ScreensArrangeTab.qml"), QStringLiteral("screensArrange"), &screens, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto item = [&host](const char* name) {
            return PageHost::findQuickItem(host.page, QString::fromLatin1(name));
        };
        QTRY_VERIFY(item("screenArrangement"));
        const QStringList anchors = manifestAnchorsForExtension(QStringLiteral("screensArrange"));
        QCOMPARE(anchors.size(), 18);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto pick = [&](const char* name, int index) {
            QQuickItem* const list = item(name);
            return list && QMetaObject::invokeMethod(list, "activated", Q_ARG(int, index));
        };
        const auto turn = [&](const char* name, bool on) {
            QQuickItem* const control = item(name);
            return control && control->isEnabled() && control->setProperty("checked", on)
                && QMetaObject::invokeMethod(control, "toggled");
        };
        const auto type = [&](const char* name, int number) {
            QQuickItem* const field = item(name);
            return field && field->setProperty("value", number) && QMetaObject::invokeMethod(field, "valueModified");
        };
        const auto click = [&](const char* name) {
            QQuickItem* const button = item(name);
            return button && button->isVisible() && QMetaObject::invokeMethod(button, "clicked");
        };

        // The page starts with the primary screen, and the map chooses another one.
        QVERIFY(item("screenTile:DP-1") && item("screenTile:HDMI-A-1"));
        QCOMPARE(item("screenModeControl")->property("displayText").toString(), QStringLiteral("2560 × 1440, 144 Hz"));
        QCOMPARE(item("primaryScreenControl")->property("displayText").toString(), QStringLiteral("DP-1"));
        QVERIFY(click("screenTile:HDMI-A-1"));
        QTRY_COMPARE(item("screenModeControl")->property("displayText").toString(),
                     QStringLiteral("1920 × 1080, 60 Hz"));

        QVERIFY(pick("screenModeControl", 1));
        QCOMPARE(screenOf(screens, "HDMI-A-1").value(QLatin1String("pixelWidth")).toInt(), 1280);
        QVERIFY(pick("screenRotationControl", 1));
        QCOMPARE(screenOf(screens, "HDMI-A-1").value(QLatin1String("transform")).toString(), QStringLiteral("90"));
        QVERIFY(type("screenPositionY", 40));
        QCOMPARE(screenOf(screens, "HDMI-A-1").value(QLatin1String("y")).toInt(), 40);
        QVERIFY(item("screenScaleControl")->setProperty("value", 150.0));
        QVERIFY(QMetaObject::invokeMethod(item("screenScaleControl"), "moved"));
        QCOMPARE(screenOf(screens, "HDMI-A-1").value(QLatin1String("scale")).toDouble(), 1.5);
        QVERIFY(pick("screenMirrorControl", 1));
        QCOMPARE(screenOf(screens, "HDMI-A-1").value(QLatin1String("mirrorOf")).toString(), QStringLiteral("DP-1"));
        // A mirror has the place of its source.
        QTRY_VERIFY(!item("screenTile:HDMI-A-1"));
        QVERIFY(!item("screenPositionY")->isEnabled());
        QVERIFY(pick("screenMirrorControl", 0));
        QVERIFY(turn("screenEnabledControl", false));
        // One screen stays on.
        QVERIFY(click("screenTile:DP-1"));
        QTRY_VERIFY(!item("screenEnabledControl")->isEnabled());
        screens.discard();
        QTRY_VERIFY(item("screenEnabledControl")->isEnabled());

        // The settings are for all screens until the user chooses one.
        QVERIFY(turn("allowTearingControl", true));
        QVERIFY(screens.allowTearing());
        QVERIFY(turn("directScanoutControl", false));
        QVERIFY(!screens.directScanout());
        QVERIFY(QMetaObject::invokeMethod(item("refreshScreenBar"), "screenPicked",
                                          Q_ARG(QString, QStringLiteral("DP-1"))));
        QVERIFY(turn("directScanoutControl", true));
        QVERIFY(!screens.directScanout());
        QCOMPARE(screenOf(screens, "DP-1").value(QLatin1String("directScanout")).toBool(), true);
        QCOMPARE(screenOf(screens, "HDMI-A-1").value(QLatin1String("directScanout")).toBool(), false);
        QVERIFY(pick("newScreenPositionControl", 4));
        QCOMPARE(screens.fallbackPlacement(), QStringLiteral("mirror-primary"));
        QVERIFY(pick("primaryScreenControl", 1));
        QCOMPARE(screenOf(screens, "HDMI-A-1").value(QLatin1String("primary")).toBool(), true);

        // The arrangements
        QVERIFY(click("currentArrangementSave"));
        QTRY_VERIFY(item("currentArrangementNameField")->isVisible());
        QVERIFY(click("currentArrangementNameAccept"));
        QCOMPARE(item("currentArrangementNameField")->property("errorText").toString(), QStringLiteral("Enter a name"));
        QVERIFY(item("currentArrangementNameField")->setProperty("text", QStringLiteral("Desk")));
        QVERIFY(click("currentArrangementNameAccept"));
        QTRY_VERIFY(item("arrangement0"));
        QVERIFY(screens.saveArrangement(QStringLiteral("Couch")));
        QTRY_VERIFY(item("arrangementRename1"));
        QVERIFY(click("arrangementRename1"));
        QTRY_VERIFY(item("arrangementName1Field")->isVisible());
        QVERIFY(item("arrangementName1Field")->setProperty("text", QStringLiteral("Desk")));
        QVERIFY(click("arrangementName1Accept"));
        QCOMPARE(item("arrangementName1Field")->property("errorText").toString(),
                 QStringLiteral("This name exists already"));
        QVERIFY(item("arrangementName1Field")->setProperty("text", QStringLiteral("Sofa")));
        QVERIFY(click("arrangementName1Accept"));
        QCOMPARE(screens.arrangements().at(1).toMap().value(QLatin1String("name")).toString(), QStringLiteral("Sofa"));
        QVERIFY(click("arrangementRemove0"));
        QCOMPARE(screens.arrangements().size(), 1);

        // A monitor that is not connected
        QVERIFY(item("savedScreen0"));
        QCOMPARE(item("savedScreen0")->property("text").toString(), QStringLiteral("Acme TV"));
        QVERIFY(click("savedScreenRemove0"));
        QVERIFY(screens.savedScreens().isEmpty());
        QTRY_VERIFY(!item("sectionSavedScreens")->isVisible());

        // Without a screen only the settings for all of them show.
        screens.setConnectedScreens({});
        QTRY_VERIFY(item("noScreens")->isVisible());
        QVERIFY(!item("screenArrangement")->isVisible());
        QVERIFY(!item("sectionSelectedScreen")->isVisible());
        host.verifyNoWarnings();
    }

    void aDragMovesAScreen()
    {
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        ScreensDomain screens(&store, nullptr);
        screens.setConnectedScreens(storyScreens());
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.loadExtension(QStringLiteral("ScreensArrangeTab.qml"), QStringLiteral("screensArrange"), &screens, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        QTRY_VERIFY(PageHost::findQuickItem(host.page, QStringLiteral("screenTile:HDMI-A-1")));
        QQuickItem* const tile = PageHost::findQuickItem(host.page, QStringLiteral("screenTile:HDMI-A-1"));
        QQuickItem* const other = PageHost::findQuickItem(host.page, QStringLiteral("screenTile:DP-1"));
        QTRY_VERIFY(tile->width() > 20 && other->width() > 20);
        QVERIFY(tile->x() > other->x());
        const QPoint start = tile->mapToScene({tile->width() / 2, tile->height() / 2}).toPoint();
        // To the top, where its edge snaps to the one of the other screen
        const int up = static_cast<int>(std::lround(tile->y() - other->y()));
        QVERIFY(up > 0);
        QTest::mousePress(host.window.get(), Qt::LeftButton, {}, start);
        for (int step = 1; step <= 4; ++step) {
            QTest::mouseMove(host.window.get(), start - QPoint(0, (up + 12) * step / 4));
        }
        QTest::mouseMove(host.window.get(), start - QPoint(0, up));
        QVERIFY(!screens.isDirty());
        QTest::mouseRelease(host.window.get(), Qt::LeftButton, {}, start - QPoint(0, up));
        QTRY_VERIFY(screens.isDirty());
        QCOMPARE(screenOf(screens, "HDMI-A-1").value(QLatin1String("x")).toInt(), 2560);
        QCOMPARE(screenOf(screens, "HDMI-A-1").value(QLatin1String("y")).toInt(), 0);
        host.verifyNoWarnings();
    }

    void screensColorTab()
    {
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        ScreensDomain screens(&store, nullptr);
        screens.setConnectedScreens(storyScreens());
        SharedDomain shared(&screens);
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.loadExtension(QStringLiteral("ScreensColorTab.qml"), QStringLiteral("screensColor"), &shared, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto item = [&host](const char* name) {
            return PageHost::findQuickItem(host.page, QString::fromLatin1(name));
        };
        QTRY_VERIFY(item("hdrControl"));
        const QStringList anchors = manifestAnchorsForExtension(QStringLiteral("screensColor"));
        QCOMPARE(anchors.size(), 3);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        QVERIFY(!item("sdrBrightnessControl")->isEnabled());
        QVERIFY(item("hdrControl")->setProperty("checked", true));
        QVERIFY(QMetaObject::invokeMethod(item("hdrControl"), "toggled"));
        QVERIFY(screens.hdr());
        QVERIFY(screens.isDirty());
        QVERIFY(!shared.isDirty());
        QVERIFY(item("sdrBrightnessControl")->isEnabled());
        QVERIFY(!item("luminanceMaximum")->isEnabled());

        QVERIFY(
            QMetaObject::invokeMethod(item("colorScreenBar"), "screenPicked", Q_ARG(QString, QStringLiteral("DP-1"))));
        QTRY_VERIFY(item("luminanceMaximum")->isEnabled());
        QVERIFY(item("luminanceMaximum")->setProperty("value", 800));
        QVERIFY(QMetaObject::invokeMethod(item("luminanceMaximum"), "valueModified"));
        QCOMPARE(screenOf(screens, "DP-1").value(QLatin1String("hdrMaxLuminance")).toInt(), 800);
        QCOMPARE(screenOf(screens, "DP-1").value(QLatin1String("ownColor")).toBool(), true);

        // A monitor without HDR
        QVERIFY(QMetaObject::invokeMethod(item("colorScreenBar"), "screenPicked",
                                          Q_ARG(QString, QStringLiteral("HDMI-A-1"))));
        QTRY_VERIFY(!item("hdrControl")->isEnabled());
        QCOMPARE(item("hdrControl")->property("checked").toBool(), false);
        host.verifyNoWarnings();
    }

    void theQuestionShowsAboveThePage()
    {
        MockPhosphor phosphor;
        QVERIFY(phosphor.start());
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        ScreensDomain screens(&store, phosphor.bridge.get());
        QTRY_COMPARE(screens.screens().size(), 2);
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.loadExtension(QStringLiteral("ScreensArrangeTab.qml"), QStringLiteral("screensArrange"), &screens, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        QTRY_VERIFY(PageHost::findQuickItem(host.page, QStringLiteral("screenArrangement")));
        QSignalSpy results(&screens, &ScreensDomain::applyResult);
        const auto card = [&host] {
            return PageHost::findQuickItem(host.window->contentItem(), QStringLiteral("keepSettingsCard"));
        };
        QVERIFY(!screens.isQuestionShown());

        screens.setScreenScale(QStringLiteral("DP-1"), 1.5);
        screens.apply();
        QTRY_VERIFY(screens.isQuestionShown());
        QTRY_VERIFY(card());
        QTRY_VERIFY(card()->hasActiveFocus());
        QVERIFY(card()->property("text").toString().startsWith(QLatin1String("The old resolution comes back in ")));
        // Enter does not keep a picture that the user perhaps does not see.
        QTest::keyClick(host.window.get(), Qt::Key_Return);
        QTRY_COMPARE(screens.confirmSeconds(), 0);
        QCOMPARE(phosphor.outputs.confirms, 0);
        phosphor.router.broadcastEvent(QStringLiteral("outputs"), QStringLiteral("configurationReverted"),
                                       QJsonArray{QJsonObject()});
        QTRY_COMPARE(results.count(), 1);
        QTRY_VERIFY(!screens.isQuestionShown());

        screens.setScreenScale(QStringLiteral("DP-1"), 1.5);
        screens.apply();
        QTRY_VERIFY(screens.isQuestionShown());
        QQuickItem* const keep = PageHost::findQuickItem(card(), QStringLiteral("accept"));
        QVERIFY(keep);
        QVERIFY(QMetaObject::invokeMethod(keep, "clicked"));
        QTRY_COMPARE(results.count(), 2);
        QCOMPARE(phosphor.outputs.confirms, 1);
        QTRY_VERIFY(!screens.isQuestionShown());
        host.verifyNoWarnings();
    }

    void pictures()
    {
        const QString folder = qEnvironmentVariable("PHOSPHOR_W3_SHOT_DIR");
        if (folder.isEmpty()) {
            return;
        }
        MockPhosphor phosphor;
        QVERIFY(phosphor.start());
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        ScreensDomain screens(&store, phosphor.bridge.get());
        QTRY_COMPARE(screens.screens().size(), 2);
        PhosphorControl::ApplicationController app;
        {
            PageHost host;
            host.loadExtension(QStringLiteral("ScreensArrangeTab.qml"), QStringLiteral("screensArrange"), &screens,
                               &app);
            QTRY_VERIFY(PageHost::findQuickItem(host.page, QStringLiteral("screenArrangement")));
            const auto shoot = [&](const char* name, int height = 1500, const char* list = "") {
                host.captureShots(QString::fromLatin1(name), folder, height, QString::fromLatin1(list));
            };
            shoot("screens-arrange");
            shoot("screens-arrange-primary-list", 1500, "primaryScreenControl");
            shoot("screens-arrange-mode-list", 1500, "screenModeControl");
            shoot("screens-arrange-rotation-list", 1500, "screenRotationControl");
            shoot("screens-arrange-mirror-list", 1500, "screenMirrorControl");
            shoot("screens-arrange-new-list", 1500, "newScreenPositionControl");
            QVERIFY(screens.saveArrangement(QStringLiteral("Desk")));
            QVERIFY(screens.saveArrangement(QStringLiteral("Couch")));
            screens.setScreenScale(QStringLiteral("DP-1"), 1.25);
            screens.setScreenTransform(QStringLiteral("HDMI-A-1"), QStringLiteral("90"));
            screens.setScreenVrr(QStringLiteral("DP-1"), QStringLiteral("on"));
            screens.setAllowTearing(true);
            QQuickItem* const bar = PageHost::findQuickItem(host.page, QStringLiteral("refreshScreenBar"));
            QVERIFY(QMetaObject::invokeMethod(bar, "screenPicked", Q_ARG(QString, QStringLiteral("DP-1"))));
            QQuickItem* const rename = PageHost::findQuickItem(host.page, QStringLiteral("arrangementRename1"));
            QVERIFY(rename && QMetaObject::invokeMethod(rename, "clicked"));
            shoot("screens-arrange-changed", 1620);
            screens.apply();
            QTRY_VERIFY(screens.isQuestionShown());
            shoot("screens-arrange-question", 760);
            screens.goBack();
            QTRY_VERIFY(!screens.isQuestionShown());
            QTRY_COMPARE_WITH_TIMEOUT(screens.isDirty(), false, 6000);
            phosphor.outputs.outputList.clear();
            screens.refreshScreens();
            QTRY_VERIFY(screens.screens().isEmpty());
            shoot("screens-arrange-none", 1100);
            host.verifyNoWarnings();
        }
        phosphor.outputs.outputList = storyScreens();
        screens.refreshScreens();
        QTRY_COMPARE(screens.screens().size(), 2);
        {
            SharedDomain shared(&screens);
            PageHost host;
            host.loadExtension(QStringLiteral("ScreensColorTab.qml"), QStringLiteral("screensColor"), &shared, &app);
            QTRY_VERIFY(PageHost::findQuickItem(host.page, QStringLiteral("hdrControl")));
            host.captureShots(QStringLiteral("screens-color"), folder, 360);
            screens.setHdr(true);
            QQuickItem* const bar = PageHost::findQuickItem(host.page, QStringLiteral("colorScreenBar"));
            QVERIFY(QMetaObject::invokeMethod(bar, "screenPicked", Q_ARG(QString, QStringLiteral("DP-1"))));
            screens.setScreenSdrBrightness(QStringLiteral("DP-1"), 300);
            host.captureShots(QStringLiteral("screens-color-screen"), folder, 360);
            host.verifyNoWarnings();
        }
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("QSG_RHI_BACKEND", "software");
    QQuickStyle::setStyle(QStringLiteral("Phosphor.Style"));
    QGuiApplication app(argc, argv);
    TestPhase14ControlModuleTabs tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "test_phase14_control_module_tabs.moc"
