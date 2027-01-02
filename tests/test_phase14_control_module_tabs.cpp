// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The tabs and sections of the settings module that show on pages of the placement module, without that module. The
// page Workspaces is here too, which the placement module has for other desktops. test_phase14_control_module_placement
// loads both modules.

#include <configurationdomain.h>
#include <gesturesdomain.h>
#include <graphicsdomain.h>
#include <phosphorconfigstore.h>
#include <phosphoripcbridge.h>
#include <phosphorqmli18n.h>
#include <pluginsdomain.h>
#include <screensdomain.h>
#include <shareddomain.h>
#include <shellsurfacesdomain.h>
#include <workspacespagecontroller.h>

#include "ControlModulePage.h"

#include <PhosphorControl/ApplicationController.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QAccessible>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QQuickItem>
#include <QQuickStyle>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTranslator>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/QQmlExtensionPlugin>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <memory>
#include <utility>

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

/// The user types a number into a field and presses Return.
void typeNumber(const PageHost& host, QQuickItem* field, const QByteArray& number)
{
    auto* const editor = field->property("contentItem").value<QQuickItem*>();
    editor->forceActiveFocus();
    QVERIFY(QMetaObject::invokeMethod(editor, "selectAll"));
    for (const char character : number) {
        QTest::keyClick(host.window.get(), character);
    }
    QTest::keyClick(host.window.get(), Qt::Key_Return);
    QTRY_COMPARE(field->property("value").toInt(), number.toInt());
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

class MockPlugins final : public QObject
{
    Q_OBJECT

public:
    QVariantList pluginList = {plugin("tags", "Window tags"), plugin("history", "Focus history")};
    int reloads = 0;

    static QVariantMap plugin(const char* id, const char* name, const char* error = "")
    {
        return {{QStringLiteral("id"), QString::fromLatin1(id)},
                {QStringLiteral("name"), QString::fromLatin1(name)},
                {QStringLiteral("lastError"), QString::fromLatin1(error)}};
    }

    Q_INVOKABLE QVariantMap status() const
    {
        return {{QStringLiteral("plugins"), pluginList}};
    }

    Q_INVOKABLE QVariantMap reload()
    {
        ++reloads;
        return status();
    }

Q_SIGNALS:
    void changed();
};

/// A connection to a Phosphor that only has the screens and the plugins
struct MockPhosphor
{
    QTemporaryDir dir;
    PhosphorIpc::IpcRouter router;
    MockOutputs outputs;
    MockConfig config;
    MockPlugins plugins;
    std::unique_ptr<PhosphorIpcBridge> bridge;

    bool start()
    {
        const QString socket = dir.filePath(QStringLiteral("p.sock"));
        if (!dir.isValid() || !router.registerTarget(QStringLiteral("outputs"), &outputs)
            || !router.registerTarget(QStringLiteral("config"), &config)
            || !router.registerTarget(QStringLiteral("plugins"), &plugins) || !router.start(socket)) {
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

/// Takes the addresses that the desktop opens otherwise
class UrlTaker final : public QObject
{
    Q_OBJECT

public:
    QList<QUrl> urls;

    Q_INVOKABLE void take(const QUrl& url)
    {
        urls.append(url);
    }
};

/// A catalog with a form of its own for 2 to 4, as Polish has: "few: %n fingers" and "many: %n fingers"
class PluralForms final : public QTranslator
{
public:
    PluralForms()
    {
        QCoreApplication::installTranslator(this);
    }

    ~PluralForms() override
    {
        QCoreApplication::removeTranslator(this);
    }

    QString translate(const char* context, const char* sourceText, const char*, int n) const override
    {
        const QString source = QString::fromUtf8(sourceText);
        if (qstrcmp(context, "phosphor") != 0 || !source.contains(QLatin1String("%n"))) {
            return {};
        }
        return (n >= 2 && n <= 4 ? QStringLiteral("few: ") : QStringLiteral("many: ")) + source;
    }

    bool isEmpty() const override
    {
        return false;
    }
};

/// The graphics cards that the story of the page Compatibility has
QVariantList storyGraphicsCards()
{
    return {QVariantMap{{QStringLiteral("value"), QStringLiteral("/dev/dri/card1")},
                        {QStringLiteral("text"), QStringLiteral("AMD Radeon RX 7800 XT")}},
            QVariantMap{{QStringLiteral("value"), QStringLiteral("/dev/dri/card2")},
                        {QStringLiteral("text"), QStringLiteral("Intel UHD 770")}}};
}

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
        // MockPhosphor has only the targets that these pages use, so the connection cannot subscribe to the others.
        QTest::failOnWarning(QRegularExpression(QStringLiteral("^(?!Failed to subscribe to )")));
    }

    void sourcePurity()
    {
        const QDir folder(QStringLiteral(PHOSPHOR_CONTROL_MODULE_QML_DIR));
        const QRegularExpression color(QStringLiteral(R"("#[0-9A-Fa-f]{3,8}")"));
        for (const QString& name : {QStringLiteral("ExtensionPage.qml"), QStringLiteral("KeepSettingsDialog.qml"),
                                    QStringLiteral("NameField.qml"), QStringLiteral("ScreenArrangement.qml"),
                                    QStringLiteral("ScreensArrangeTab.qml"), QStringLiteral("ScreensColorTab.qml"),
                                    QStringLiteral("GesturesEdgesTab.qml"),
                                    QStringLiteral("GesturesTouchpadSection.qml"), QStringLiteral("ValueListRow.qml"),
                                    QStringLiteral("WorkspacesPage.qml"), QStringLiteral("WorkspacesBehaviorTab.qml"),
                                    QStringLiteral("WorkspacesNamedTab.qml"), QStringLiteral("ConfigurationRows.qml"),
                                    QStringLiteral("GraphicsTab.qml"), QStringLiteral("HistoryHold.qml"),
                                    QStringLiteral("PluginsTab.qml"), QStringLiteral("ShellSurfacesSection.qml")}) {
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
        // The section "Selected screen" stays at its screen.
        QVERIFY(item("screenTile:DP-1")->property("checked").toBool());
        // Two screens cannot show each other.
        screens.setScreenMirror(QStringLiteral("HDMI-A-1"), QStringLiteral("DP-1"));
        QTRY_COMPARE(item("screenMirrorControl")->property("options").toList().size(), 1);
        screens.setScreenMirror(QStringLiteral("HDMI-A-1"), QString());
        QTRY_COMPARE(item("screenMirrorControl")->property("options").toList().size(), 2);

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
        // The keys go back to the button that opened the field, and do not go away with the last row.
        host.window->requestActivate();
        QTRY_VERIFY(host.window->isActive());
        QTRY_VERIFY(item("arrangementRename1")->hasActiveFocus());
        QVERIFY(click("arrangementRemove0"));
        QCOMPARE(screens.arrangements().size(), 1);
        QTRY_VERIFY(!item("arrangement1"));
        item("arrangementRemove0")->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(click("arrangementRemove0"));
        QTRY_VERIFY(item("currentArrangementSave")->hasActiveFocus());
        QVERIFY(click("currentArrangementSave"));
        QTRY_VERIFY(item("currentArrangementNameField")->hasActiveFocus());
        QTest::keyClick(host.window.get(), Qt::Key_Escape);
        QTRY_VERIFY(item("currentArrangementSave")->hasActiveFocus());

        // A monitor that is not connected
        QVERIFY(item("savedScreen0"));
        QCOMPARE(item("savedScreen0")->property("text").toString(), QStringLiteral("Acme TV"));
        // The button "Save" is hidden while its field is open.
        QVERIFY(click("currentArrangementSave"));
        QTRY_VERIFY(item("currentArrangementNameField")->hasActiveFocus());
        QVERIFY(item("currentArrangementNameField")->setProperty("text", QStringLiteral("Half")));
        item("savedScreenRemove0")->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(click("savedScreenRemove0"));
        QVERIFY(screens.savedScreens().isEmpty());
        QTRY_VERIFY(!item("sectionSavedScreens")->isVisible());
        QTRY_VERIFY(item("currentArrangementNameField")->hasActiveFocus());
        QCOMPARE(item("currentArrangementNameField")->property("text").toString(), QStringLiteral("Half"));

        // The selected screen is the same one after a lost connection.
        QVERIFY(click("screenTile:HDMI-A-1"));
        screens.setConnectedScreens({});
        screens.setConnectedScreens(storyScreens());
        QTRY_VERIFY(item("screenTile:HDMI-A-1") && item("screenTile:HDMI-A-1")->property("checked").toBool());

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

        // The screen goes away while the user holds it, and its tile is for another one then.
        screens.discard();
        QVariantList left;
        for (const QVariant& screen : storyScreens()) {
            if (screen.toMap().value(QLatin1String("name")).toString() != QLatin1String("DP-1")) {
                left.append(screen);
            }
        }
        QCOMPARE(left.size(), 1);
        QVariantMap third = left.first().toMap();
        third.insert(QStringLiteral("name"), QStringLiteral("DP-3"));
        third.insert(QStringLiteral("x"), third.value(QStringLiteral("x")).toInt() + 1920);
        QVariantList two = left;
        two.append(third);
        QVariantList three = storyScreens();
        three.append(third);
        screens.setConnectedScreens(three);
        QTRY_VERIFY(PageHost::findQuickItem(host.page, QStringLiteral("screenTile:DP-3")));
        QQuickItem* const held = PageHost::findQuickItem(host.page, QStringLiteral("screenTile:DP-1"));
        QVERIFY(held);
        const QPoint grip = held->mapToScene({held->width() / 2, held->height() / 2}).toPoint();
        QTest::mousePress(host.window.get(), Qt::LeftButton, {}, grip);
        QTest::mouseMove(host.window.get(), grip + QPoint(0, 20));
        QTest::mouseMove(host.window.get(), grip + QPoint(0, 30));
        screens.setConnectedScreens(two);
        QTest::mouseMove(host.window.get(), grip + QPoint(0, 40));
        QTest::mouseRelease(host.window.get(), Qt::LeftButton, {}, grip + QPoint(0, 40));
        QTRY_VERIFY(!PageHost::findQuickItem(host.page, QStringLiteral("screenTile:DP-1")));
        QVERIFY(!screens.isDirty());

        // One screen alone has no place to go to.
        screens.setConnectedScreens(left);
        QTRY_VERIFY(!PageHost::findQuickItem(host.page, QStringLiteral("screenTile:DP-3")));
        QQuickItem* const alone = PageHost::findQuickItem(host.page, QStringLiteral("screenTile:HDMI-A-1"));
        QVERIFY(alone);
        const QPoint middle = alone->mapToScene({alone->width() / 2, alone->height() / 2}).toPoint();
        QTest::mousePress(host.window.get(), Qt::LeftButton, {}, middle);
        QTest::mouseMove(host.window.get(), middle + QPoint(25, 0));
        QTest::mouseMove(host.window.get(), middle + QPoint(40, 0));
        QTest::mouseRelease(host.window.get(), Qt::LeftButton, {}, middle + QPoint(40, 0));
        QVERIFY(!screens.isDirty());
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
        // The text that the field shows.
        const auto luminance = [&item](const char* name) {
            const auto* const editor = item(name)->property("contentItem").value<QQuickItem*>();
            const QQuickItem* const dash = PageHost::findQuickItem(item(name), QStringLiteral("noNumber"));
            return (dash->isVisible() ? dash->property("text").toString() : QString())
                + (editor->opacity() > 0 ? editor->property("text").toString() : QString());
        };
        QCOMPARE(luminance("luminanceMinimum"), QStringLiteral("–"));
        QCOMPARE(luminance("luminanceMaximum"), QStringLiteral("–"));

        QVERIFY(
            QMetaObject::invokeMethod(item("colorScreenBar"), "screenPicked", Q_ARG(QString, QStringLiteral("DP-1"))));
        QTRY_VERIFY(item("luminanceMaximum")->isEnabled());
        QCOMPARE(luminance("luminanceMinimum"), QStringLiteral("0"));
        typeNumber(host, item("luminanceMaximum"), "800");
        QCOMPARE(luminance("luminanceMaximum"), QStringLiteral("800"));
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
        // The question has the keyboard. Its ring shows only after the Tab key.
        QTRY_VERIFY(card()->hasActiveFocus());
        QVERIFY(!card()->property("visualFocus").toBool());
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
        QTRY_VERIFY(card()->hasActiveFocus());
        // The time on the screen goes down. A screen reader does not read it again each second.
        const auto spoken = [&card] {
            QAccessibleInterface* const accessible = QAccessible::queryAccessibleInterface(card());
            return accessible ? accessible->text(QAccessible::Description) : QString();
        };
        const QString shownFirst = card()->property("text").toString();
        const QString spokenFirst = spoken();
        QVERIFY(spokenFirst.startsWith(QLatin1String("The old resolution comes back in ")));
        QTRY_VERIFY(card()->property("text").toString() != shownFirst);
        QCOMPARE(spoken(), spokenFirst);
        QTest::keyClick(host.window.get(), Qt::Key_Tab);
        QTRY_VERIFY(keep->property("visualFocus").toBool());
        QVERIFY(QMetaObject::invokeMethod(keep, "clicked"));
        QTRY_COMPARE(results.count(), 2);
        QCOMPARE(phosphor.outputs.confirms, 1);
        QTRY_VERIFY(!screens.isQuestionShown());
        host.verifyNoWarnings();
    }

    void aNewerValueOfTheSameGestureStays()
    {
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        const QString section = QStringLiteral("gestures");
        const auto write = [&](const char* binding) {
            QString error;
            return store.writeSectionObject(
                section,
                {{QStringLiteral("bindings"), QJsonArray{QJsonDocument::fromJson(QByteArray(binding)).object()}}},
                error);
        };
        const auto inFile = [&] {
            QString error;
            QJsonObject gestures;
            return store.readSectionObject(section, gestures, error)
                ? gestures.value(QLatin1String("bindings")).toArray()
                : QJsonArray();
        };
        QVERIFY(write(R"({"gesture": "swipe:5:up", "action": "overview"})"));
        GesturesDomain gestures(&store);
        QVERIFY(gestures.setBinding(QStringLiteral("swipe:5:up"), QStringLiteral("maximize")));
        QVERIFY(write(R"({"gesture": "swipe:5:up", "command": "true", "id": "mine"})"));
        gestures.apply();
        QCOMPARE(inFile(),
                 (QJsonArray{QJsonObject{{QStringLiteral("gesture"), QStringLiteral("swipe:5:up")},
                                         {QStringLiteral("action"), QStringLiteral("maximize")},
                                         {QStringLiteral("id"), QStringLiteral("mine")}}}));
        QVERIFY(!gestures.isDirty());
        // The page knows the new form, so it can also remove it from the file.
        QVERIFY(gestures.removeBinding(0));
        gestures.apply();
        QCOMPARE(inFile(), QJsonArray());
    }

    void gesturesTouchpadSection()
    {
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        QString error;
        QVERIFY(store.writeSectionObject(
            QStringLiteral("gestures"),
            {{QStringLiteral("bindings"),
              QJsonArray{
                  QJsonObject{{QStringLiteral("gesture"), QStringLiteral("swipe:5:up")},
                              {QStringLiteral("command"), QJsonArray{QStringLiteral("foot"), QStringLiteral("-e")}}}}}},
            error));
        GesturesDomain gestures(&store);
        SharedDomain shared(&gestures);
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.loadExtension(QStringLiteral("GesturesTouchpadSection.qml"), QStringLiteral("gesturesTouchpad"), &shared,
                           &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto item = [&host](const QString& name) {
            return PageHost::findQuickItem(host.page, name);
        };
        QTRY_VERIFY(item(QStringLiteral("swipeDistancePxControl")));
        const QStringList anchors = manifestAnchorsForExtension(QStringLiteral("gesturesTouchpad"));
        QCOMPARE(anchors.size(), 7);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }

        // Each list shows and changes its own setting, and the reset button brings the default back.
        const QHash<QString, QString> defaults{{QStringLiteral("swipe3Horizontal"), QStringLiteral("Scroll strip")},
                                               {QStringLiteral("swipe3Vertical"), QStringLiteral("None")},
                                               {QStringLiteral("swipe4Horizontal"), QStringLiteral("Switch workspace")},
                                               {QStringLiteral("swipe4Vertical"), QStringLiteral("Overview")}};
        const QStringList values{QStringLiteral("none"), QStringLiteral("workspace-switch"), QStringLiteral("overview"),
                                 QStringLiteral("scrolling-pan")};
        for (auto it = defaults.cbegin(); it != defaults.cend(); ++it) {
            QQuickItem* const list = item(it.key() + QStringLiteral("Control"));
            QQuickItem* const row = item(it.key() + QStringLiteral("Row"));
            QVERIFY2(list && row, qPrintable(it.key()));
            QCOMPARE(list->property("displayText").toString(), it.value());
            const QVariant before = gestures.property(it.key().toLatin1().constData());
            for (int index = 0; index < values.size(); ++index) {
                QVERIFY(QMetaObject::invokeMethod(list, "activated", Q_ARG(int, index)));
                QCOMPARE(gestures.property(it.key().toLatin1().constData()).toString(), values.at(index));
                QCOMPARE(row->property("modified").toBool(), values.at(index) != before.toString());
            }
            QVERIFY(QMetaObject::invokeMethod(row, "reset"));
            QCOMPARE(gestures.property(it.key().toLatin1().constData()), before);
        }
        QVERIFY(!gestures.isDirty());

        for (const QString& name : {QStringLiteral("invertHorizontal"), QStringLiteral("invertVertical")}) {
            QQuickItem* const control = item(name + QStringLiteral("Control"));
            QVERIFY2(control, qPrintable(name));
            QVERIFY(control->setProperty("checked", true));
            QVERIFY(QMetaObject::invokeMethod(control, "toggled"));
            QCOMPARE(gestures.property(name.toLatin1().constData()).toBool(), true);
        }
        QVERIFY(QMetaObject::invokeMethod(item(QStringLiteral("invertDirectionRow")), "resetColumn",
                                          Q_ARG(QString, QStringLiteral("invertVertical"))));
        QVERIFY(gestures.invertHorizontal() && !gestures.invertVertical());
        QQuickItem* const distance = item(QStringLiteral("swipeDistancePxControl"));
        QVERIFY(distance->setProperty("value", 205.0));
        QVERIFY(QMetaObject::invokeMethod(distance, "moved"));
        QCOMPARE(gestures.swipeDistancePx(), 205);
        QVERIFY(gestures.isDirty() && !shared.isDirty());

        // A command of the file stays, and a new gesture comes after it.
        QCOMPARE(item(QStringLiteral("gesture0"))->property("text").toString(),
                 QStringLiteral("5-finger swipe up: foot -e"));
        QQuickItem* const gesture = item(QStringLiteral("gestureAddGesture"));
        QQuickItem* const action = item(QStringLiteral("gestureAddAction"));
        QQuickItem* const add = item(QStringLiteral("gestureAdd"));
        QVERIFY(gesture && action && add);
        QCOMPARE(gesture->property("displayText").toString(), QStringLiteral("4-finger pinch in"));
        QCOMPARE(gestures.availableGestures().size(), 20);
        const QVariantList actions = gestures.availableActions();
        const auto overview = std::ranges::find_if(actions, [](const QVariant& option) {
            return option.toMap().value(QStringLiteral("value")) == QLatin1String("overview");
        });
        QVERIFY(overview != actions.cend());
        QVERIFY(QMetaObject::invokeMethod(action, "activated",
                                          Q_ARG(int, static_cast<int>(std::distance(actions.cbegin(), overview)))));
        QVERIFY(QMetaObject::invokeMethod(add, "clicked"));
        QCOMPARE(gestures.bindings().size(), 2);
        QCOMPARE(gestures.bindings().at(1).toMap().value(QStringLiteral("gesture")).toString(),
                 QStringLiteral("pinch:4:in"));
        QTRY_VERIFY(item(QStringLiteral("gesture1")));
        QCOMPARE(item(QStringLiteral("gesture1"))->property("text").toString(),
                 QStringLiteral("4-finger pinch in: Toggle overview"));

        // The button of the last row goes with it, so the keys go to the button that adds a gesture.
        host.window->requestActivate();
        QTRY_VERIFY(host.window->isActive());
        item(QStringLiteral("gestureRemove1"))->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(QMetaObject::invokeMethod(item(QStringLiteral("gestureRemove0")), "clicked"));
        QCOMPARE(gestures.bindings().size(), 1);
        QCOMPARE(gestures.bindings().constFirst().toMap().value(QStringLiteral("gesture")).toString(),
                 QStringLiteral("pinch:4:in"));
        QTRY_VERIFY(add->hasActiveFocus());
        host.verifyNoWarnings();
    }

    void gestureTexts()
    {
        GesturesDomain gestures(nullptr);
        const auto text = [&gestures](const QString& gesture) {
            for (const QVariant& option : gestures.availableGestures()) {
                if (option.toMap().value(QStringLiteral("value")) == gesture) {
                    return option.toMap().value(QStringLiteral("text")).toString();
                }
            }
            return QString();
        };
        const PluralForms catalog;
        PhosphorQmlI18n texts;
        QCOMPARE(texts.i18np(QStringLiteral("%n seconds"), 3), QStringLiteral("few: 3 seconds"));
        QCOMPARE(text(QStringLiteral("pinch:2:in")), QStringLiteral("2-finger pinch in"));
        QCOMPARE(text(QStringLiteral("pinch:5:out")), QStringLiteral("5-finger pinch out"));
        QCOMPARE(text(QStringLiteral("swipe:3:left")), QStringLiteral("3-finger swipe left"));
        QCOMPARE(text(QStringLiteral("swipe:5:right")), QStringLiteral("5-finger swipe right"));
        QCOMPARE(text(QStringLiteral("swipe:4:up")), QStringLiteral("4-finger swipe up"));
        QCOMPARE(text(QStringLiteral("swipe:5:down")), QStringLiteral("5-finger swipe down"));
        QCOMPARE(text(QStringLiteral("swipe:2:down")), QString());
    }

    void gesturesEdgesTab()
    {
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        GesturesDomain gestures(&store);
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.loadExtension(QStringLiteral("GesturesEdgesTab.qml"), QStringLiteral("gesturesEdges"), &gestures, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto item = [&host](const QString& name) {
            return PageHost::findQuickItem(host.page, name);
        };
        QTRY_VERIFY(item(QStringLiteral("dndEdgeDelayMsControl")));
        const QStringList anchors = manifestAnchorsForExtension(QStringLiteral("gesturesEdges"));
        QCOMPARE(anchors.size(), 5);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }

        // A click on a place selects it, and the list below the picture changes the action of this place only.
        QQuickItem* const row = item(QStringLiteral("screenEdgeActionRow"));
        QQuickItem* const list = item(QStringLiteral("screenEdgeActionControl"));
        QVERIFY(row && list);
        const QList<std::pair<QString, QString>> places{
            {QStringLiteral("topLeft"), QStringLiteral("Top left corner")},
            {QStringLiteral("edgeTop"), QStringLiteral("Top edge")},
            {QStringLiteral("topRight"), QStringLiteral("Top right corner")},
            {QStringLiteral("edgeLeft"), QStringLiteral("Left edge")},
            {QStringLiteral("edgeRight"), QStringLiteral("Right edge")},
            {QStringLiteral("bottomLeft"), QStringLiteral("Bottom left corner")},
            {QStringLiteral("edgeBottom"), QStringLiteral("Bottom edge")},
            {QStringLiteral("bottomRight"), QStringLiteral("Bottom right corner")}};
        for (const auto& [setting, text] : places) {
            QQuickItem* const place = item(QStringLiteral("screenEdge:") + setting);
            QVERIFY2(place, qPrintable(setting));
            QTest::mouseClick(host.window.get(), Qt::LeftButton, {},
                              place->mapToScene({place->width() / 2, place->height() / 2}).toPoint());
            QTRY_COMPARE(row->property("text").toString(), text);
            QVERIFY(place->property("checked").toBool());
            QCOMPARE(list->property("displayText").toString(), QStringLiteral("None"));
            QVERIFY(QMetaObject::invokeMethod(list, "activated", Q_ARG(int, 3)));
            QCOMPARE(gestures.property(setting.toLatin1().constData()).toString(), QStringLiteral("workspace-prev"));
            QCOMPARE(place->property("actionText").toString(), QStringLiteral("Previous workspace"));
        }
        // The longest text in each place does not overlap its neighbor.
        for (qsizetype i = 0; i < places.size(); ++i) {
            const QQuickItem* const one = item(QStringLiteral("screenEdge:") + places.at(i).first);
            for (qsizetype j = i + 1; j < places.size(); ++j) {
                const QQuickItem* const other = item(QStringLiteral("screenEdge:") + places.at(j).first);
                const QRectF a(one->position(), one->size());
                QVERIFY2(!a.intersects(QRectF(other->position(), other->size())),
                         qPrintable(places.at(i).first + QLatin1Char(' ') + places.at(j).first));
            }
        }
        QVERIFY(QMetaObject::invokeMethod(row, "reset"));
        QCOMPARE(gestures.bottomRight(), QStringLiteral("none"));
        QCOMPARE(gestures.edgeBottom(), QStringLiteral("workspace-prev"));

        const auto slide = [&](const char* name, double value) {
            QQuickItem* const slider = item(QString::fromLatin1(name));
            return slider && slider->setProperty("value", value) && QMetaObject::invokeMethod(slider, "moved");
        };
        QVERIFY(slide("hotCornerDelayMsControl", 0));
        QCOMPARE(gestures.hotCornerDelayMs(), 0);
        QVERIFY(slide("hotCornerBarrierPxControl", 20));
        QCOMPARE(gestures.hotCornerBarrierPx(), 20);
        QVERIFY(slide("dndEdgeDelayMsControl", 800));
        QCOMPARE(gestures.dndEdgeDelayMs(), 800);
        QQuickItem* const dragging = item(QStringLiteral("dndEdgeWorkspaceSwitchControl"));
        QVERIFY(dragging->setProperty("checked", false));
        QVERIFY(QMetaObject::invokeMethod(dragging, "toggled"));
        QVERIFY(!gestures.dndEdgeWorkspaceSwitch());
        QTRY_VERIFY(!item(QStringLiteral("dndEdgeDelayMsControl"))->isEnabled());
        host.verifyNoWarnings();
    }

    void workspacesPage()
    {
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        WorkspacesPageController workspaces(QStringLiteral("phosphor:workspaces"), &store);
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.load(QStringLiteral("WorkspacesPage.qml"), &workspaces, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto item = [&host](const QString& name) {
            return PageHost::findQuickItem(host.page, name);
        };
        const auto click = [&item](const QString& name) {
            QQuickItem* const button = item(name);
            return button && button->isVisible() && button->isEnabled() && QMetaObject::invokeMethod(button, "clicked");
        };
        // The page reveals the result of a search as soon as it loads, so a hidden row must never be the target.
        QCOMPARE(
            host.page->property("_searchAnchors").toMap().value(QStringLiteral("workspaceCount")).value<QQuickItem*>(),
            item(QStringLiteral("dynamicWorkspacesRow")));
        host.verifyCentered(1100);
        host.verifyCentered(920);
        const QStringList anchors = manifestAnchorsForPage(QStringLiteral("workspaces"));
        QCOMPARE(anchors.size(), 5);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        QQuickItem* const tabs = item(QStringLiteral("workspacesTabSlot"));
        QVERIFY(tabs);
        QVERIFY(
            QMetaObject::invokeMethod(host.page, "revealAnchor", Q_ARG(QVariant, QStringLiteral("dynamicWorkspaces"))));
        QCOMPARE(tabs->property("currentTabId").toString(), QStringLiteral("behavior"));

        // The number shows only when the user chooses it.
        QQuickItem* const count = item(QStringLiteral("workspaceCountRow"));
        QQuickItem* const dynamic = item(QStringLiteral("dynamicWorkspacesControl"));
        QVERIFY(count && dynamic);
        QVERIFY(!count->isVisible());
        // A search for it then finds the switch that shows it.
        const auto countTarget = [&host] {
            const QVariantMap anchors = host.page->property("_searchAnchors").toMap();
            return anchors.value(QStringLiteral("workspaceCount")).value<QQuickItem*>();
        };
        QCOMPARE(countTarget(), item(QStringLiteral("dynamicWorkspacesRow")));
        QVERIFY(dynamic->setProperty("checked", false));
        QVERIFY(QMetaObject::invokeMethod(dynamic, "toggled"));
        QVERIFY(!workspaces.dynamic());
        QTRY_VERIFY(count->isVisible());
        QCOMPARE(countTarget(), count);
        QQuickItem* const number = item(QStringLiteral("workspaceCountControl"));
        QVERIFY(number->setProperty("value", 7));
        QVERIFY(QMetaObject::invokeMethod(number, "valueModified"));
        QCOMPARE(workspaces.count(), 7);
        QVERIFY(QMetaObject::invokeMethod(count, "reset"));
        QCOMPARE(workspaces.count(), 4);
        QVERIFY(QMetaObject::invokeMethod(item(QStringLiteral("workspacesPerScreenControl")), "picked",
                                          Q_ARG(QVariant, true)));
        QVERIFY(workspaces.perOutput());
        QVERIFY(
            QMetaObject::invokeMethod(item(QStringLiteral("workspaceWrapControl")), "picked", Q_ARG(QVariant, true)));
        QVERIFY(workspaces.wrap());

        // Named workspaces
        QVERIFY(
            QMetaObject::invokeMethod(host.page, "revealAnchor", Q_ARG(QVariant, QStringLiteral("namedWorkspaces"))));
        QTRY_COMPARE(tabs->property("currentTabId").toString(), QStringLiteral("named"));
        QQuickItem* const empty = item(QStringLiteral("noNamedWorkspaces"));
        QQuickItem* const field = item(QStringLiteral("newWorkspaceName"));
        QQuickItem* const add = item(QStringLiteral("newWorkspaceAdd"));
        QQuickItem* const refusal = item(QStringLiteral("newWorkspaceRefusal"));
        QVERIFY(empty && field && add && refusal);
        QTRY_VERIFY(empty->isVisible());
        QVERIFY(!add->isEnabled() && !refusal->isVisible());
        for (const QString& name : {QStringLiteral("Code"), QStringLiteral("Web"), QStringLiteral("Chat")}) {
            QVERIFY(field->setProperty("text", name));
            QVERIFY(click(QStringLiteral("newWorkspaceAdd")));
            QCOMPARE(field->property("text").toString(), QString());
        }
        QTRY_VERIFY(!empty->isVisible());
        QCOMPARE(workspaces.names(),
                 (QStringList{QStringLiteral("Code"), QStringLiteral("Web"), QStringLiteral("Chat")}));

        // A name that exists gives the reason at once, and it goes when the other workspace goes.
        QVERIFY(field->setProperty("text", QStringLiteral(" Web ")));
        QTRY_VERIFY(refusal->isVisible());
        QCOMPARE(refusal->property("text").toString(), QStringLiteral("A different workspace has this name"));
        QVERIFY(!add->isEnabled());
        QVERIFY(workspaces.renameAt(1, QStringLiteral("Mail")));
        QTRY_VERIFY(!refusal->isVisible());
        QVERIFY(field->setProperty("text", QString()));

        // A row keeps its state while it moves.
        QQuickItem* const mail = item(QStringLiteral("namedWorkspace1"));
        QVERIFY(mail);
        QCOMPARE(mail->property("text").toString(), QStringLiteral("Mail"));
        QVERIFY(mail->setProperty("expanded", true));
        QVERIFY(QMetaObject::invokeMethod(mail, "moved", Q_ARG(int, -5)));
        QCOMPARE(workspaces.names(),
                 (QStringList{QStringLiteral("Mail"), QStringLiteral("Code"), QStringLiteral("Chat")}));
        QCOMPARE(item(QStringLiteral("namedWorkspace0")), mail);
        QVERIFY(mail->property("expanded").toBool());
        QVERIFY(QMetaObject::invokeMethod(mail, "moved", Q_ARG(int, 1)));
        QCOMPARE(workspaces.names(),
                 (QStringList{QStringLiteral("Code"), QStringLiteral("Mail"), QStringLiteral("Chat")}));
        QCOMPARE(item(QStringLiteral("namedWorkspace1")), mail);

        // A name that the workspace cannot have gives the old one back.
        QQuickItem* const name = item(QStringLiteral("namedWorkspaceName1"));
        QVERIFY(name);
        QVERIFY(name->setProperty("text", QStringLiteral("Chat")));
        QVERIFY(QMetaObject::invokeMethod(name, "editingFinished"));
        QCOMPARE(name->property("errorText").toString(), QStringLiteral("A different workspace has this name"));
        QCOMPARE(name->property("text").toString(), QStringLiteral("Mail"));
        QVERIFY(name->setProperty("text", QStringLiteral("Music")));
        QVERIFY(QMetaObject::invokeMethod(name, "editingFinished"));
        QCOMPARE(name->property("errorText").toString(), QString());
        QCOMPARE(workspaces.names().at(1), QStringLiteral("Music"));
        QCOMPARE(item(QStringLiteral("namedWorkspace1")), mail);

        // The keys stay at the same place, and go to the field for a new name with the last row.
        host.window->requestActivate();
        QTRY_VERIFY(host.window->isActive());
        const auto remove = [&](int index) {
            item(QStringLiteral("namedWorkspaceRemove") + QString::number(index))->forceActiveFocus(Qt::TabFocusReason);
            return click(QStringLiteral("namedWorkspaceRemove") + QString::number(index));
        };
        QVERIFY(remove(1));
        QCOMPARE(workspaces.names(), (QStringList{QStringLiteral("Code"), QStringLiteral("Chat")}));
        QTRY_VERIFY(item(QStringLiteral("namedWorkspaceRemove1"))->hasActiveFocus());
        QVERIFY(remove(1));
        QTRY_VERIFY(item(QStringLiteral("namedWorkspaceRemove0"))->hasActiveFocus());
        QVERIFY(remove(0));
        QVERIFY(workspaces.names().isEmpty());
        QTRY_VERIFY(field->hasActiveFocus());
        QTRY_VERIFY(empty->isVisible());
        workspaces.discard();

        // A name that came after the page read the file stays.
        QString error;
        const QString section = QStringLiteral("workspaces");
        QVERIFY(
            store.writeSectionObject(section, {{QStringLiteral("names"), QJsonArray{QStringLiteral("web")}}}, error));
        workspaces.discard();
        QVERIFY(workspaces.renameAt(0, QStringLiteral("www")));
        QVERIFY(store.writeSectionObject(
            section, {{QStringLiteral("names"), QJsonArray{QStringLiteral("web"), QStringLiteral("mail")}}}, error));
        workspaces.apply();
        QCOMPARE(workspaces.names(), (QStringList{QStringLiteral("www"), QStringLiteral("mail")}));
        QVERIFY(!workspaces.isDirty());
        host.verifyNoWarnings();
    }

    void workspacePictures()
    {
        const QString folder = qEnvironmentVariable("PHOSPHOR_W3_SHOT_DIR");
        if (folder.isEmpty()) {
            return;
        }
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        WorkspacesPageController workspaces(QStringLiteral("phosphor:workspaces"), &store);
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.load(QStringLiteral("WorkspacesPage.qml"), &workspaces, &app);
        QTRY_VERIFY(PageHost::findQuickItem(host.page, QStringLiteral("workspacesTabSlot")));
        host.captureShots(QStringLiteral("workspaces-behavior"), folder, 420);
        workspaces.setDynamic(false);
        workspaces.setWrap(true);
        host.captureShots(QStringLiteral("workspaces-behavior-fixed"), folder, 420);
        QVERIFY(
            QMetaObject::invokeMethod(host.page, "revealAnchor", Q_ARG(QVariant, QStringLiteral("namedWorkspaces"))));
        host.captureShots(QStringLiteral("workspaces-named-none"), folder, 520);
        for (const QString& name : {QStringLiteral("Code"), QStringLiteral("Web"), QStringLiteral("Chat")}) {
            QVERIFY(workspaces.addName(name));
        }
        QQuickItem* row = nullptr;
        QTRY_VERIFY((row = PageHost::findQuickItem(host.page, QStringLiteral("namedWorkspace0"))));
        QVERIFY(row->setProperty("expanded", true));
        host.captureShots(QStringLiteral("workspaces-named"), folder, 520);
        QQuickItem* const field = PageHost::findQuickItem(host.page, QStringLiteral("newWorkspaceName"));
        QVERIFY(field && field->setProperty("text", QStringLiteral("Code")));
        host.captureShots(QStringLiteral("workspaces-named-taken"), folder, 520);
        host.verifyNoWarnings();
    }

    void graphicsTab()
    {
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        GraphicsDomain graphics(&store, storyGraphicsCards());
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.loadExtension(QStringLiteral("GraphicsTab.qml"), QStringLiteral("compatibilityGraphics"), &graphics, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto item = [&host](const char* name) {
            return PageHost::findQuickItem(host.page, QString::fromLatin1(name));
        };
        QTRY_VERIFY(item("primaryGpuControl"));
        const QStringList anchors = manifestAnchorsForExtension(QStringLiteral("compatibilityGraphics"));
        QCOMPARE(anchors.size(), 5);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        QVERIFY(item("xwaylandNote")->isVisible());
        for (const char* name : {"xwaylandEnabled", "explicitSync"}) {
            QQuickItem* const control = item(QByteArray(name).append("Control").constData());
            QVERIFY2(control && control->property("checked").toBool(), name);
            QVERIFY(control->setProperty("checked", false));
            QVERIFY(QMetaObject::invokeMethod(control, "toggled"));
            QCOMPARE(graphics.property(name), QVariant(false));
        }
        for (const QString& mode : {QStringLiteral("compositor"), QStringLiteral("unscaled"), QStringLiteral("app")}) {
            QVERIFY(QMetaObject::invokeMethod(item("xwaylandScaleModeControl"), "picked", Q_ARG(QVariant, mode)));
            QCOMPARE(graphics.xwaylandScaleMode(), mode);
        }
        QVERIFY(QMetaObject::invokeMethod(item("cursorHardwarePolicyControl"), "picked",
                                          Q_ARG(QVariant, QStringLiteral("software"))));
        QCOMPARE(graphics.cursorHardwarePolicy(), QStringLiteral("software"));
        QQuickItem* const cards = item("primaryGpuControl");
        QCOMPARE(cards->property("displayText").toString(), QStringLiteral("Automatic"));
        QCOMPARE(cards->property("count").toInt(), 3);
        QVERIFY(QMetaObject::invokeMethod(cards, "activated", Q_ARG(int, 2)));
        QCOMPARE(graphics.primaryGpu(), QStringLiteral("/dev/dri/card2"));
        QCOMPARE(cards->property("displayText").toString(), QStringLiteral("Intel UHD 770"));
        // A card that is not there stays as it is in the file.
        graphics.setPrimaryGpu(QStringLiteral("/dev/dri/card9"));
        QCOMPARE(cards->property("displayText").toString(), QStringLiteral("/dev/dri/card9"));
        for (const char* row : {"xwaylandEnabledRow", "explicitSyncRow", "cursorHardwarePolicyRow", "primaryGpuRow"}) {
            QVERIFY2(item(row) && item(row)->property("modified").toBool(), row);
            QVERIFY(QMetaObject::invokeMethod(item(row), "reset"));
            QVERIFY2(!item(row)->property("modified").toBool(), row);
        }
        QVERIFY(!graphics.isDirty());
        host.verifyNoWarnings();
    }

    void pluginsTab()
    {
        MockPhosphor phosphor;
        QVERIFY(phosphor.start());
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        QString error;
        QVERIFY(store.writeSectionObject(
            QStringLiteral("plugins"),
            {{QStringLiteral("disabled"), QJsonArray{QStringLiteral("history"), QStringLiteral("old-one")}},
             {QStringLiteral("paths"), QJsonArray{QStringLiteral("/opt/one"), QStringLiteral("/opt/two")}}},
            error));
        PluginsDomain plugins(&store, phosphor.bridge.get());
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.loadExtension(QStringLiteral("PluginsTab.qml"), QStringLiteral("compatibilityPlugins"), &plugins, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto item = [&host](const char* name) {
            return PageHost::findQuickItem(host.page, QString::fromLatin1(name));
        };
        const auto turn = [&item](const char* name, bool on) {
            QQuickItem* const control = item(name);
            return control && control->setProperty("checked", on) && QMetaObject::invokeMethod(control, "toggled");
        };
        QTRY_VERIFY(item("plugin2"));
        const QStringList anchors = manifestAnchorsForExtension(QStringLiteral("compatibilityPlugins"));
        QCOMPARE(anchors.size(), 5);
        QQuickItem* const limits = item("pluginLimits");
        QVERIFY(limits && !limits->property("expanded").toBool());
        const double closedHeight = limits->height();
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        // The address of a limit opens its row and keeps it open, also with reduced motion and directly after the
        // address of another limit (workspace#423).
        QVERIFY(host.motion->setProperty("slow", 1));
        const QString timeLimit = QStringLiteral("phosphor:pluginTimeout");
        const QString memoryLimit = QStringLiteral("phosphor:pluginMemoryCap");
        for (const bool isReduced : {true, false}) {
            for (const QStringList& addresses : {QStringList{memoryLimit}, QStringList{timeLimit, memoryLimit}}) {
                QVERIFY(host.motion->setProperty("reduced", true));
                QVERIFY(limits->setProperty("expanded", false));
                QTRY_COMPARE(limits->height(), closedHeight);
                QVERIFY(host.motion->setProperty("reduced", isReduced));
                for (const QString& address : addresses) {
                    QVERIFY(QMetaObject::invokeMethod(host.page, "revealAnchor", Q_ARG(QVariant, QVariant(address))));
                    QVERIFY(limits->property("expanded").toBool());
                }
                QTRY_VERIFY(!host.page->property("_revealPendingItem").value<QObject*>());
                QVERIFY(limits->property("expanded").toBool());
                QVERIFY(item("pluginMemoryCapControl")->isVisible());
            }
        }
        QVERIFY(host.motion->setProperty("reduced", true));
        QVERIFY(host.motion->setProperty("slow", 0));

        // The plugins of Phosphor come first, then the one that only the file names.
        QCOMPARE(item("plugin0")->property("text").toString(), QStringLiteral("Window tags"));
        QCOMPARE(item("plugin1")->property("text").toString(), QStringLiteral("Focus history"));
        QCOMPARE(item("plugin2")->property("text").toString(), QStringLiteral("old-one"));
        QVERIFY(item("pluginControl0")->property("checked").toBool());
        QVERIFY(!item("pluginControl1")->property("checked").toBool());
        QVERIFY(turn("pluginControl0", false));
        QVERIFY(turn("pluginControl1", true));
        QCOMPARE(plugins.disabled(), (QStringList{QStringLiteral("old-one"), QStringLiteral("tags")}));

        const auto slide = [&item](const char* name, double value) {
            QQuickItem* const slider = item(name);
            return slider && slider->setProperty("value", value) && QMetaObject::invokeMethod(slider, "moved");
        };
        QVERIFY(slide("pluginTimeoutControl", 250));
        QCOMPARE(plugins.timeoutMs(), 250);
        QVERIFY(slide("pluginMemoryCapControl", 32));
        QCOMPARE(plugins.memoryCapMiB(), 32);
        QVERIFY(QMetaObject::invokeMethod(item("pluginMemoryCapRow"), "reset"));
        QCOMPARE(plugins.memoryCapMiB(), 16);

        QVERIFY(!item("pluginError"));
        phosphor.plugins.pluginList[0] = MockPlugins::plugin("tags", "Window tags", "line 3: no value");
        QVERIFY(QMetaObject::invokeMethod(item("pluginsReload"), "clicked"));
        QTRY_COMPARE(phosphor.plugins.reloads, 1);
        QTRY_VERIFY(item("pluginError"));
        QCOMPARE(item("pluginError")->property("text").toString(), QStringLiteral("Window tags: line 3: no value"));

        // Without plugins the rows cannot change, and the folders stay.
        QVERIFY(turn("pluginsEnabledControl", false));
        QVERIFY(!plugins.enabled());
        QTRY_VERIFY(!item("pluginControl0")->isEnabled());
        QVERIFY(item("pluginFolderAdd")->isEnabled());

        host.window->requestActivate();
        QTRY_VERIFY(host.window->isActive());
        QCOMPARE(item("pluginFolder0")->property("text").toString(), QStringLiteral("/opt/one"));
        QVERIFY(QMetaObject::invokeMethod(item("pluginFolderRemove0"), "clicked"));
        QCOMPARE(plugins.paths(), QStringList{QStringLiteral("/opt/two")});
        item("pluginFolderRemove0")->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(QMetaObject::invokeMethod(item("pluginFolderRemove0"), "clicked"));
        QVERIFY(plugins.paths().isEmpty());
        QTRY_VERIFY(item("pluginFolderAdd")->hasActiveFocus());

        // What came into the file after the page read it stays, and a wrong number shows as the default, as in
        // Phosphor.
        const QString section = QStringLiteral("plugins");
        const auto read = [](const char* json) {
            return QJsonDocument::fromJson(json).object();
        };
        QVERIFY(store.writeSectionObject(section, read(R"({"disabled": ["a"], "paths": ["/one"], "timeoutMs": 9999})"),
                                         error));
        plugins.discard();
        QCOMPARE(plugins.timeoutMs(), 100);
        plugins.setPluginDisabled(QStringLiteral("c"), true);
        QVERIFY(store.writeSectionObject(
            section, read(R"({"disabled": ["a", "b"], "paths": ["/one", "/two"], "timeoutMs": 9999})"), error));
        plugins.apply();
        QCOMPARE(QSet<QString>(plugins.disabled().cbegin(), plugins.disabled().cend()),
                 (QSet<QString>{QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c")}));
        QCOMPARE(plugins.paths(), (QStringList{QStringLiteral("/one"), QStringLiteral("/two")}));
        QVERIFY(!plugins.isDirty());
        host.verifyNoWarnings();
    }

    void configurationRows()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("config.json"));
        PhosphorConfigStore store(path);
        ConfigurationDomain configuration(&store);
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.loadExtension(QStringLiteral("ConfigurationRows.qml"), QStringLiteral("compatibilityConfiguration"),
                           &configuration, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto item = [&host](const char* name) {
            return PageHost::findQuickItem(host.page, QString::fromLatin1(name));
        };
        QTRY_VERIFY(item("configImport"));
        const QStringList anchors = manifestAnchorsForExtension(QStringLiteral("compatibilityConfiguration"));
        QCOMPARE(anchors.size(), 3);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        QCOMPARE(item("sectionFiles")->property("text").toString(), QStringLiteral("Files"));
        QVERIFY(!item("configFileControl")->isEnabled());
        QVERIFY(!item("configurationMistake")->isVisible());
        QQuickItem* const reload = item("configWatchReloadControl");
        QVERIFY(reload && reload->setProperty("checked", false));
        QVERIFY(QMetaObject::invokeMethod(reload, "toggled"));
        QVERIFY(!configuration.configWatchReload());
        configuration.apply();
        QTRY_VERIFY(item("configFileControl")->isEnabled());

        // The test takes the address, so no program of the desktop opens.
        UrlTaker taker;
        QDesktopServices::setUrlHandler(QStringLiteral("file"), &taker, "take");
        const auto restore = qScopeGuard([] {
            QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
        });
        QVERIFY(QMetaObject::invokeMethod(item("configFileControl"), "clicked"));
        QCOMPARE(taker.urls, QList<QUrl>{QUrl::fromLocalFile(path)});
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("{\n  \"render\": tru\n}\n");
        file.close();
        QTRY_VERIFY(item("configurationMistake")->isVisible());
        QVERIFY(QMetaObject::invokeMethod(item("configurationMistakeOpen"), "clicked"));
        QCOMPARE(taker.urls.size(), 2);

        // The result of an import or an export shows until the user closes it.
        const QString good = dir.filePath(QStringLiteral("good.json"));
        QFile backup(good);
        QVERIFY(backup.open(QIODevice::WriteOnly));
        backup.write("{}");
        backup.close();
        QVERIFY(!item("configurationResult")->isVisible());
        QVERIFY(!configuration.importConfigFromFile(path));
        QTRY_VERIFY(item("configurationResult")->isVisible());
        QCOMPARE(item("configurationResult")->property("kind").toString(), QStringLiteral("error"));
        const auto result = [&item] {
            return item("configurationResult")->property("text").toString();
        };
        QCOMPARE(result(), QStringLiteral("config.json is not imported. Line 2 is not correct."));
        const auto importText = [&](const QByteArray& text) {
            const QString name = dir.filePath(QStringLiteral("other.json"));
            QFile other(name);
            if (!other.open(QIODevice::WriteOnly | QIODevice::Truncate) || other.write(text) != text.size()) {
                return QString();
            }
            other.close();
            return configuration.importConfigFromFile(name) ? QString() : result();
        };
        QCOMPARE(importText(""), QStringLiteral("other.json is not imported. An error occurred."));
        const QString wrongValue = importText(R"({"configWatchReload": "no"})");
        QVERIFY2(wrongValue.startsWith(QLatin1String("other.json is not imported. configWatchReload")),
                 qPrintable(wrongValue));
        // The log gets the original reason of each failure that follows.
        const QRegularExpression parserReason(QStringLiteral("config\\.json does not parse: "));
        const QRegularExpression writeReason(QStringLiteral("target exists and is not a regular file"));
        QTest::ignoreMessage(QtWarningMsg, parserReason);
        QVERIFY(!configuration.exportConfigToFile(dir.filePath(QStringLiteral("none/copy.json"))));
        QVERIFY2(result().startsWith(QLatin1String("copy.json is not exported. ")), qPrintable(result()));
        QVERIFY(result().endsWith(QLatin1Char('.')));
        QVERIFY2(!result().contains(dir.path()), qPrintable(result()));
        // The file of Phosphor still has its mistake. Neither its path nor the text of the parser shows.
        const QString copy = dir.filePath(QStringLiteral("copy.json"));
        QTest::ignoreMessage(QtWarningMsg, parserReason);
        QVERIFY(!configuration.exportConfigToFile(copy));
        QCOMPARE(result(), QStringLiteral("copy.json is not exported. Line 2 of the file of Phosphor is not correct."));
        QVERIFY(!QFileInfo::exists(copy));
        QVERIFY(configuration.importConfigFromFile(good));
        QCOMPARE(item("configurationResult")->property("kind").toString(), QStringLiteral("success"));
        QVERIFY(configuration.configWatchReload());
        QTRY_VERIFY(!item("configurationMistake")->isVisible());
        // Qt names the path of a target that is not a regular file. This also fails for the administrator.
        const QString device = dir.filePath(QStringLiteral("null.json"));
        QVERIFY(QFile::link(QStringLiteral("/dev/null"), device));
        QTest::ignoreMessage(QtWarningMsg, writeReason);
        QVERIFY(!configuration.exportConfigToFile(device));
        QCOMPARE(result(), QStringLiteral("null.json is not exported. The file cannot be written."));
        QVERIFY(QFile::remove(path));
        QVERIFY(QFile::link(QStringLiteral("/dev/null"), path));
        QTest::ignoreMessage(QtWarningMsg, writeReason);
        QVERIFY(!configuration.importConfigFromFile(good));
        QCOMPARE(result(), QStringLiteral("good.json is not imported. The file of Phosphor cannot be written."));
        QVERIFY(QMetaObject::invokeMethod(item("configurationResult"), "dismissed"));
        QTRY_VERIFY(!item("configurationResult")->isVisible());
        host.verifyNoWarnings();
    }

    void shellSurfacesSection()
    {
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        QString error;
        const auto rule = [](const char* json) {
            return QJsonDocument::fromJson(json).object();
        };
        const QJsonObject wrong = rule(R"({"namespace": " ", "hideInOverview": true})");
        const QJsonObject dock = rule(R"({"namespace": "dock*", "hideInOverview": false, "note": "mine"})");
        QVERIFY(store.writeSectionArray(QStringLiteral("layerRules"),
                                        {rule(R"({"namespace": " waybar ", "overviewBackdrop": true})"), wrong, dock,
                                         rule(R"({"namespace": "osd"})")},
                                        error));
        ShellSurfacesDomain surfaces(&store);
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.loadExtension(QStringLiteral("ShellSurfacesSection.qml"), QStringLiteral("shellSurfaces"), &surfaces,
                           &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto item = [&host](const char* name) {
            return PageHost::findQuickItem(host.page, QString::fromLatin1(name));
        };
        const auto turn = [&](const char* name, bool isOn) {
            QQuickItem* const control = item(name);
            return control && control->setProperty("checked", isOn) && QMetaObject::invokeMethod(control, "toggled");
        };
        QTRY_VERIFY(item("shellSurface2"));
        const QStringList anchors = manifestAnchorsForExtension(QStringLiteral("shellSurfaces"));
        QCOMPARE(anchors.size(), 1);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        QCOMPARE(surfaces.names(),
                 (QStringList{QStringLiteral("waybar"), QStringLiteral("dock*"), QStringLiteral("osd")}));
        QVERIFY(item("shellSurfaceBackdrop0Control")->property("checked").toBool());
        QVERIFY(!item("shellSurfaceHide0Control")->property("checked").toBool());

        // A switch that is on and off again leaves nothing to save, with and without a value in the file.
        for (const char* name : {"shellSurfaceHide1Control", "shellSurfaceHide2Control"}) {
            QVERIFY(turn(name, true));
            QVERIFY(surfaces.isDirty());
            QVERIFY(turn(name, false));
            QVERIFY(!surfaces.isDirty());
        }

        // A row goes with its name, and the keys stay at the same place.
        QQuickItem* const last = item("shellSurface2");
        QVERIFY(last->setProperty("expanded", true));
        host.window->requestActivate();
        QTRY_VERIFY(host.window->isActive());
        item("shellSurfaceRemove0")->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(QMetaObject::invokeMethod(item("shellSurfaceRemove0"), "clicked"));
        QTRY_VERIFY(item("shellSurfaceRemove0") && item("shellSurfaceRemove0")->hasActiveFocus());
        QCOMPARE(item("shellSurface1"), last);
        QVERIFY(last->property("expanded").toBool());
        QVERIFY(turn("shellSurfaceHide0Control", true));

        // The save keeps the entry that the page does not show, and what the page does not know.
        surfaces.apply();
        QVERIFY(!surfaces.isDirty());
        QJsonArray saved;
        QVERIFY(store.readSectionArray(QStringLiteral("layerRules"), saved, error));
        QJsonObject hidden = dock;
        hidden.insert(QLatin1StringView("hideInOverview"), true);
        QCOMPARE(saved, (QJsonArray{wrong, hidden, rule(R"({"namespace": "osd"})")}));

        // A rule with a wrong flag does nothing in Phosphor, so a change also takes that flag away.
        QVERIFY(store.writeSectionArray(QStringLiteral("layerRules"),
                                        {rule(R"({"namespace": "bar", "overviewBackdrop": "yes"})")}, error));
        surfaces.discard();
        QVERIFY(surfaces.setHideInOverview(0, true));
        surfaces.apply();
        QVERIFY(store.readSectionArray(QStringLiteral("layerRules"), saved, error));
        QCOMPARE(saved, (QJsonArray{rule(R"({"namespace": "bar", "hideInOverview": true})")}));
        // The file gets a new value for the same rule while the page has a change.
        QVERIFY(surfaces.setOverviewBackdrop(0, true));
        QVERIFY(store.writeSectionArray(QStringLiteral("layerRules"),
                                        {rule(R"({"namespace": "bar", "hideInOverview": false, "note": "mine"})")},
                                        error));
        surfaces.apply();
        QVERIFY(store.readSectionArray(QStringLiteral("layerRules"), saved, error));
        QCOMPARE(saved,
                 (QJsonArray{rule(
                     R"({"namespace": "bar", "hideInOverview": false, "note": "mine", "overviewBackdrop": true})")}));
        // The keys do not stay in a section that is gone.
        QTRY_VERIFY(item("shellSurfaceRemove0"));
        QQuickItem* const content = host.window->contentItem();
        QQuickItem before(content);
        before.setSize({10, 10});
        before.setActiveFocusOnTab(true);
        before.stackBefore(content->childItems().first());
        item("shellSurfaceRemove0")->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(QMetaObject::invokeMethod(item("shellSurfaceRemove0"), "clicked"));
        QVERIFY(surfaces.names().isEmpty());
        QTRY_VERIFY(!item("module-extension:phosphor:shellSurfaces")->isVisible());
        QTRY_VERIFY(before.hasActiveFocus());
        QVERIFY(store.writeSectionArray(QStringLiteral("layerRules"), {dock, rule(R"({"namespace": "osd"})")}, error));
        surfaces.discard();

        // The section goes with the last row, and comes back.
        QQuickItem* const frame = item("module-extension:phosphor:shellSurfaces");
        QVERIFY(frame && frame->isVisible());
        surfaces.resetToDefaults();
        QTRY_VERIFY(!frame->isVisible());
        surfaces.discard();
        QTRY_VERIFY(frame->isVisible());
        QCOMPARE(surfaces.names(), (QStringList{QStringLiteral("dock*"), QStringLiteral("osd")}));
        host.verifyNoWarnings();
    }

    void shellSurfacePictures()
    {
        const QString folder = qEnvironmentVariable("PHOSPHOR_W3_SHOT_DIR");
        if (folder.isEmpty()) {
            return;
        }
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        QString error;
        QVERIFY(store.writeSectionArray(QStringLiteral("layerRules"),
                                        {QJsonObject{{QStringLiteral("namespace"), QStringLiteral("waybar")},
                                                     {QStringLiteral("overviewBackdrop"), true}},
                                         QJsonObject{{QStringLiteral("namespace"), QStringLiteral("dock*")}}},
                                        error));
        ShellSurfacesDomain surfaces(&store);
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.loadExtension(QStringLiteral("ShellSurfacesSection.qml"), QStringLiteral("shellSurfaces"), &surfaces,
                           &app);
        QQuickItem* row = nullptr;
        QTRY_VERIFY((row = PageHost::findQuickItem(host.page, QStringLiteral("shellSurface0"))));
        QVERIFY(row->setProperty("expanded", true));
        host.captureShots(QStringLiteral("rules-shell-surfaces"), folder, 320);
        host.verifyNoWarnings();
    }

    void compatibilityPictures()
    {
        const QString folder = qEnvironmentVariable("PHOSPHOR_W3_SHOT_DIR");
        if (folder.isEmpty()) {
            return;
        }
        MockPhosphor phosphor;
        QVERIFY(phosphor.start());
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("config.json"));
        PhosphorConfigStore store(path);
        PhosphorControl::ApplicationController app;
        {
            GraphicsDomain graphics(&store, storyGraphicsCards());
            PageHost host;
            host.loadExtension(QStringLiteral("GraphicsTab.qml"), QStringLiteral("compatibilityGraphics"), &graphics,
                               &app);
            QTRY_VERIFY(PageHost::findQuickItem(host.page, QStringLiteral("primaryGpuControl")));
            host.captureShots(QStringLiteral("compatibility-graphics"), folder, 480);
            host.captureShots(QStringLiteral("compatibility-graphics-card-list"), folder, 480,
                              QStringLiteral("primaryGpuControl"));
            graphics.setXwaylandEnabled(false);
            graphics.setXwaylandScaleMode(QStringLiteral("unscaled"));
            graphics.setPrimaryGpu(QStringLiteral("/dev/dri/card1"));
            graphics.setCursorHardwarePolicy(QStringLiteral("software"));
            host.captureShots(QStringLiteral("compatibility-graphics-changed"), folder, 480);
            host.verifyNoWarnings();
        }
        {
            PluginsDomain plugins(&store, phosphor.bridge.get());
            PageHost host;
            host.loadExtension(QStringLiteral("PluginsTab.qml"), QStringLiteral("compatibilityPlugins"), &plugins,
                               &app);
            QTRY_VERIFY(PageHost::findQuickItem(host.page, QStringLiteral("plugin1")));
            plugins.setPluginDisabled(QStringLiteral("history"), true);
            QVERIFY(plugins.addSearchPath(QStringLiteral("/usr/share/phosphor/plugins")));
            host.captureShots(QStringLiteral("compatibility-plugins"), folder, 480);
            QQuickItem* const limits = PageHost::findQuickItem(host.page, QStringLiteral("pluginLimits"));
            QVERIFY(limits && limits->setProperty("expanded", true));
            phosphor.plugins.pluginList[0] = MockPlugins::plugin("tags", "Window tags", "line 3: no value");
            plugins.reloadPlugins();
            QTRY_VERIFY(PageHost::findQuickItem(host.page, QStringLiteral("pluginError")));
            host.captureShots(QStringLiteral("compatibility-plugins-limits-error"), folder, 640);
            plugins.setEnabled(false);
            host.captureShots(QStringLiteral("compatibility-plugins-off"), folder, 640);
            phosphor.plugins.pluginList.clear();
            plugins.discard();
            plugins.reloadPlugins();
            QTRY_VERIFY(!PageHost::findQuickItem(host.page, QStringLiteral("plugin0")));
            QVERIFY(limits->setProperty("expanded", false));
            host.captureShots(QStringLiteral("compatibility-plugins-none"), folder, 480);
            host.verifyNoWarnings();
        }
        ConfigurationDomain configuration(&store);
        PageHost host;
        host.loadExtension(QStringLiteral("ConfigurationRows.qml"), QStringLiteral("compatibilityConfiguration"),
                           &configuration, &app);
        QTRY_VERIFY(PageHost::findQuickItem(host.page, QStringLiteral("configImport")));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("{}");
        file.close();
        QTRY_VERIFY(configuration.hasFile());
        host.captureShots(QStringLiteral("compatibility-configuration"), folder, 360);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("{\n  \"render\": tru\n}\n");
        file.close();
        QTRY_VERIFY(!configuration.fileMessage().isEmpty());
        QVERIFY(!configuration.importConfigFromFile(path));
        host.captureShots(QStringLiteral("compatibility-configuration-mistake"), folder, 420);
        QVERIFY(!configuration.exportConfigToFile(dir.filePath(QStringLiteral("none/copy.json"))));
        host.captureShots(QStringLiteral("compatibility-configuration-export-failed"), folder, 420);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write("{}");
        file.close();
        QTRY_VERIFY(configuration.fileMessage().isEmpty());
        QVERIFY(configuration.importConfigFromFile(path));
        host.captureShots(QStringLiteral("compatibility-configuration-imported"), folder, 420);
        host.verifyNoWarnings();
    }

    void gesturePictures()
    {
        const QString folder = qEnvironmentVariable("PHOSPHOR_W3_SHOT_DIR");
        if (folder.isEmpty()) {
            return;
        }
        QTemporaryDir dir;
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        GesturesDomain gestures(&store);
        PhosphorControl::ApplicationController app;
        {
            SharedDomain shared(&gestures);
            PageHost host;
            host.loadExtension(QStringLiteral("GesturesTouchpadSection.qml"), QStringLiteral("gesturesTouchpad"),
                               &shared, &app);
            QTRY_VERIFY(PageHost::findQuickItem(host.page, QStringLiteral("gestureAdd")));
            const auto shoot = [&](const char* name, const char* list = "") {
                host.captureShots(QString::fromLatin1(name), folder, 760, QString::fromLatin1(list));
            };
            shoot("gestures-touchpad-none");
            QVERIFY(gestures.setBinding(QStringLiteral("pinch:4:in"), QStringLiteral("overview")));
            QVERIFY(gestures.setBinding(QStringLiteral("swipe:5:up"), QStringLiteral("maximize")));
            gestures.setSwipe3Vertical(QStringLiteral("overview"));
            gestures.setInvertVertical(true);
            shoot("gestures-touchpad");
            shoot("gestures-touchpad-swipe-list", "swipe3HorizontalControl");
            shoot("gestures-touchpad-gesture-list", "gestureAddGesture");
            shoot("gestures-touchpad-action-list", "gestureAddAction");
            host.verifyNoWarnings();
        }
        PageHost host;
        host.loadExtension(QStringLiteral("GesturesEdgesTab.qml"), QStringLiteral("gesturesEdges"), &gestures, &app);
        QTRY_VERIFY(PageHost::findQuickItem(host.page, QStringLiteral("dndEdgeDelayMsControl")));
        host.captureShots(QStringLiteral("gestures-edges"), folder, 700);
        host.captureShots(QStringLiteral("gestures-edges-list"), folder, 700,
                          QStringLiteral("screenEdgeActionControl"));
        gestures.setTopLeft(QStringLiteral("overview"));
        gestures.setEdgeTop(QStringLiteral("workspace-prev"));
        gestures.setTopRight(QStringLiteral("workspace-prev"));
        gestures.setBottomRight(QStringLiteral("lock"));
        gestures.setHotCornerDelayMs(0);
        gestures.setDndEdgeWorkspaceSwitch(false);
        host.captureShots(QStringLiteral("gestures-edges-changed"), folder, 700);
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
            screens.setScreenHdr(QStringLiteral("DP-1"), true);
            screens.setScreenLuminance(QStringLiteral("DP-1"), 0, 600);
            host.captureShots(QStringLiteral("screens-color-screen-hdr"), folder, 360);
            typeNumber(host, PageHost::findQuickItem(host.page, QStringLiteral("luminanceMaximum")), "800");
            host.captureShots(QStringLiteral("screens-color-screen-typed"), folder, 360);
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
