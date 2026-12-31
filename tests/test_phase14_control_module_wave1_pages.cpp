// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <aboutpagecontroller.h>
#include <accessibilitypagecontroller.h>
#include <appearancepagecontroller.h>
#include <compatibilitypagecontroller.h>
#include <cursorpagecontroller.h>
#include <phosphorconfigstore.h>
#include <pluginspagecontroller.h>
#include <xwaylandpagecontroller.h>

#include <PhosphorControl/ApplicationController.h>

#include <QColor>
#include <QDir>
#include <QFile>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QImage>
#include <QJSValue>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlError>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>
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

struct PageHost
{
    QStringList warnings;
    QQmlEngine engine;
    std::unique_ptr<QQuickWindow> window;
    QQuickItem* page = nullptr;
    QObject* theme = nullptr;
    QObject* motion = nullptr;

    PageHost()
    {
        QObject::connect(&engine, &QQmlEngine::warnings, &engine, [this](const QList<QQmlError>& list) {
            for (const QQmlError& error : list) {
                warnings.append(error.toString());
            }
        });
    }

    ~PageHost()
    {
        if (window) {
            window->hide();
            window->close();
        }
    }

    void load(const QString& qmlFile, QObject* controller, PhosphorControl::ApplicationController* app, int width = 920,
              int height = 760)
    {
        const QString wrapper =
            QStringLiteral(
                "import QtQuick\n"
                "import Phosphor.Design\n"
                "import org.phosphor.compositor.controlmodule\n"
                "Window {\n"
                "    id: win\n"
                "    required property QtObject pageController\n"
                "    required property QtObject settingsApp\n"
                "    property alias page: pageLoader.item\n"
                "    readonly property QtObject themeObj: Theme\n"
                "    readonly property QtObject motionObj: Motion\n"
                "    width: %1\n"
                "    height: %2\n"
                "    color: Theme.surface\n"
                "    Component.onCompleted: {\n"
                "        Theme.followDesktop = false;\n"
                "        Theme.scheme = \"dark\";\n"
                "        Motion.reduced = true;\n"
                "        Motion.slow = 0;\n"
                "    }\n"
                "    Loader {\n"
                "        id: pageLoader\n"
                "        anchors.fill: parent\n"
                "        anchors.margins: Metrics.pageMargin\n"
                "        Component.onCompleted: {\n"
                "            setSource(\"qrc:/qt/qml/org/phosphor/compositor/controlmodule/qml/%3\", {\n"
                "                \"controller\": win.pageController,\n"
                "                \"settingsApp\": win.settingsApp\n"
                "            });\n"
                "        }\n"
                "    }\n"
                "}\n")
                .arg(width)
                .arg(height)
                .arg(qmlFile);

        QQmlComponent component(&engine);
        component.setData(wrapper.toUtf8(), QUrl(QStringLiteral("qrc:/test_wave1_host.qml")));
        QVERIFY2(component.status() == QQmlComponent::Ready, qPrintable(component.errorString()));

        QObject* created = component.createWithInitialProperties({
            {QStringLiteral("pageController"), QVariant::fromValue(controller)},
            {QStringLiteral("settingsApp"), QVariant::fromValue(app)},
        });
        QVERIFY2(created != nullptr, qPrintable(component.errorString()));
        window.reset(qobject_cast<QQuickWindow*>(created));
        QVERIFY(window != nullptr);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window.get()));

        QTRY_VERIFY(window->property("page").value<QQuickItem*>() != nullptr);
        page = window->property("page").value<QQuickItem*>();
        theme = window->property("themeObj").value<QObject*>();
        motion = window->property("motionObj").value<QObject*>();
        QVERIFY(page != nullptr);
        QVERIFY(theme != nullptr);
        QVERIFY(motion != nullptr);
        QTRY_VERIFY(page->width() > 0 && page->height() > 0);
        polishAll(page);
    }

    static void polishAll(QQuickItem* item)
    {
        if (!item) {
            return;
        }
        item->ensurePolished();
        for (QQuickItem* child : item->childItems()) {
            polishAll(child);
        }
    }

    void verifyCentered(int windowWidth)
    {
        window->resize(windowWidth, window->height());
        QTRY_VERIFY(std::abs(page->width() - (windowWidth - 48)) < 2.0);
        polishAll(page);
        QQuickItem* col = page->findChild<QQuickItem*>(QStringLiteral("pageColumn"));
        QVERIFY(col != nullptr);
        QTRY_VERIFY(col->width() > 0);
        const qreal leftMargin = col->x();
        const qreal rightMargin = page->width() - (col->x() + col->width());
        QVERIFY2(
            std::abs(leftMargin - rightMargin) <= 1.5,
            qPrintable(QStringLiteral("Asymmetric centering at width %1: left=%2 right=%3 pageWidth=%4 colWidth=%5")
                           .arg(windowWidth)
                           .arg(leftMargin)
                           .arg(rightMargin)
                           .arg(page->width())
                           .arg(col->width())));
    }

    void verifyAnchors(const QStringList& expectedAnchors)
    {
        const QVariantMap registered = page->property("_searchAnchors").toMap();
        for (const QString& anchor : expectedAnchors) {
            QVERIFY2(registered.contains(anchor), qPrintable(QStringLiteral("Missing search anchor: %1").arg(anchor)));
            QVERIFY2(registered.value(anchor).value<QQuickItem*>() != nullptr,
                     qPrintable(QStringLiteral("Null search anchor target: %1").arg(anchor)));
            QVERIFY(QMetaObject::invokeMethod(page, "revealAnchor", Q_ARG(QVariant, QVariant(anchor))));
            QTRY_VERIFY(page->property("_pendingRevealAnchor").toString().isEmpty());
        }
    }

    void captureShots(const QString& pageKey)
    {
        const QString dirPath = qEnvironmentVariable("PHOSPHOR_W1_SHOT_DIR");
        if (dirPath.isEmpty()) {
            return;
        }
        QDir dir(dirPath);
        QVERIFY(dir.mkpath(QStringLiteral(".")));

        window->resize(920, 760);
        QTRY_VERIFY(std::abs(page->width() - (920 - 48)) < 2.0);
        page->setProperty("contentY", 0.0);
        QVERIFY(QMetaObject::invokeMethod(page, "_cancelRevealHighlight"));
        window->contentItem()->forceActiveFocus();

        for (const QString& scheme : {QStringLiteral("dark"), QStringLiteral("light")}) {
            theme->setProperty("scheme", scheme);
            QTRY_COMPARE(theme->property("dark").toBool(), scheme == QLatin1String("dark"));
            QTRY_COMPARE(window->color(), theme->property("surface").value<QColor>());
            polishAll(window->contentItem());
            // Ensure zero-duration Tint/Fade behaviors finish one render frame before grabbing.
            QSignalSpy frameSwapped(window.get(), &QQuickWindow::afterSynchronizing);
            window->requestUpdate();
            QTRY_VERIFY(frameSwapped.count() >= 1);
            const QImage img = window->grabWindow();
            QVERIFY(!img.isNull());
            const QString outPath = dir.filePath(QStringLiteral("%1-%2.png").arg(pageKey, scheme));
            QVERIFY2(img.save(outPath), qPrintable(QStringLiteral("Failed to save screenshot: %1").arg(outPath)));
        }
        theme->setProperty("scheme", QStringLiteral("dark"));
        QTRY_COMPARE(theme->property("dark").toBool(), true);
    }

    void verifyNoWarnings()
    {
        QVERIFY2(warnings.isEmpty(), qPrintable(QStringLiteral("QML warnings:\n") + warnings.join(QLatin1Char('\n'))));
    }
};

QStringList manifestAnchorsForPage(const QString& pageId)
{
    QFile file(QStringLiteral(PHOSPHOR_MODULE_JSON_PATH));
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    QStringList out;
    for (const QJsonValue& pageVal : root.value(QLatin1String("Pages")).toArray()) {
        const QJsonObject pageObj = pageVal.toObject();
        if (pageObj.value(QLatin1String("Id")).toString() != pageId) {
            continue;
        }
        for (const QJsonValue& anchorVal : pageObj.value(QLatin1String("Anchors")).toArray()) {
            const QString a = anchorVal.toString();
            if (!a.isEmpty() && !out.contains(a)) {
                out.append(a);
            }
        }
    }
    for (const QJsonValue& searchVal : root.value(QLatin1String("Search")).toArray()) {
        const QJsonObject searchObj = searchVal.toObject();
        if (searchObj.value(QLatin1String("Page")).toString() != pageId) {
            continue;
        }
        const QString a = searchObj.value(QLatin1String("Anchor")).toString();
        if (!a.isEmpty() && !out.contains(a)) {
            out.append(a);
        }
    }
    return out;
}

void verifyRightAlignedWiderPopup(QQuickItem* combo)
{
    QVERIFY(combo != nullptr);
    QObject* popup = combo->property("popup").value<QObject*>();
    QVERIFY(popup != nullptr);
    QVERIFY(QMetaObject::invokeMethod(popup, "open"));
    QTRY_COMPARE(popup->property("visible").toBool(), true);
    const qreal comboWidth = combo->width();
    const qreal popupWidth = popup->property("width").toReal();
    const qreal popupX = popup->property("x").toReal();
    if (popupWidth > comboWidth) {
        QVERIFY2(
            std::abs(popupX - (comboWidth - popupWidth)) <= 1.0,
            qPrintable(
                QStringLiteral("Popup not right-aligned: x=%1 expected=%2").arg(popupX).arg(comboWidth - popupWidth)));
        QCOMPARE(popup->property("leftMargin").toReal(), 8.0);
        QCOMPARE(popup->property("rightMargin").toReal(), 8.0);
    }
    QVERIFY(QMetaObject::invokeMethod(popup, "close"));
    QTRY_COMPARE(popup->property("visible").toBool(), false);
}

} // namespace

class MockWhatsNew final : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool hasUnseen READ hasUnseen NOTIFY hasUnseenChanged)

public:
    explicit MockWhatsNew(QObject* parent = nullptr)
        : QObject(parent)
    {
    }

    [[nodiscard]] bool hasUnseen() const noexcept
    {
        return m_hasUnseen;
    }

    void setHasUnseen(bool unseen)
    {
        if (m_hasUnseen == unseen) {
            return;
        }
        m_hasUnseen = unseen;
        Q_EMIT hasUnseenChanged();
    }

    Q_INVOKABLE bool isModuleUnseen(const QString& moduleId) const
    {
        return m_hasUnseen && moduleId == QLatin1String("phosphor");
    }

Q_SIGNALS:
    void hasUnseenChanged();

private:
    bool m_hasUnseen = true;
};

class TestPhase14ControlModuleWave1Pages final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init()
    {
        QTest::failOnWarning(QRegularExpression(QStringLiteral(".")));
    }

    void sourcePurity()
    {
        const QStringList files = {
            QStringLiteral("AboutPage.qml"),         QStringLiteral("AccessibilityPage.qml"),
            QStringLiteral("AppearancePage.qml"),    QStringLiteral("CursorPage.qml"),
            QStringLiteral("XwaylandPage.qml"),      QStringLiteral("PluginsPage.qml"),
            QStringLiteral("CompatibilityPage.qml"),
        };
        const QRegularExpression hexColorRe(QStringLiteral(R"("#[0-9A-Fa-f]{3,8}")"));

        for (const QString& name : files) {
            const QString path = QDir(QStringLiteral(PHOSPHOR_CONTROL_MODULE_QML_DIR)).filePath(name);
            QFile file(path);
            QVERIFY2(file.open(QIODevice::ReadOnly | QIODevice::Text), qPrintable(path));
            const QString src = QString::fromUtf8(file.readAll());

            QVERIFY2(src.contains(QLatin1String("SPDX-License-Identifier: GPL-3.0-or-later")), qPrintable(name));
            QVERIFY2(src.contains(QLatin1String("pragma ComponentBehavior: Bound")), qPrintable(name));
            QVERIFY2(!src.contains(QLatin1String("Kirigami")), qPrintable(name + QStringLiteral(" mentions Kirigami")));
            QVERIFY2(!src.contains(QLatin1String("org.kde.kirigami")),
                     qPrintable(name + QStringLiteral(" imports Kirigami")));
            QVERIFY2(!src.contains(QLatin1String("QtQuick.Controls")),
                     qPrintable(name + QStringLiteral(" imports QtQuick.Controls")));
            QVERIFY2(!src.contains(QLatin1String("PhosphorMotionAnimation")),
                     qPrintable(name + QStringLiteral(" uses PhosphorMotionAnimation")));
            QVERIFY2(!src.contains(QLatin1String("%n")), qPrintable(name + QStringLiteral(" uses %n plural")));
            QVERIFY2(!hexColorRe.match(src).hasMatch(), qPrintable(name + QStringLiteral(" has hardcoded hex color")));
        }
    }

    void accessibilityPage()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        AccessibilityPageController ctrl(QStringLiteral("phosphor:accessibility"), &store, nullptr);
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("AccessibilityPage.qml"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }

        const QStringList anchors = manifestAnchorsForPage(QStringLiteral("accessibility"));
        QCOMPARE(anchors.size(), 8);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(920);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(520);
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* zoomSlider = host.page->findChild<QQuickItem*>(QStringLiteral("zoomFactorSlider"));
        auto* stepSlider = host.page->findChild<QQuickItem*>(QStringLiteral("zoomStepSlider"));
        auto* trackingSeg = host.page->findChild<QQuickItem*>(QStringLiteral("zoomTrackingSegmented"));
        auto* followSwitch = host.page->findChild<QQuickItem*>(QStringLiteral("followPointerSwitch"));
        auto* invertSwitch = host.page->findChild<QQuickItem*>(QStringLiteral("invertColorsSwitch"));
        auto* grayscaleSwitch = host.page->findChild<QQuickItem*>(QStringLiteral("grayscaleSwitch"));
        auto* reducedSwitch = host.page->findChild<QQuickItem*>(QStringLiteral("reducedMotionSwitch"));
        auto* zoomRow = host.page->findChild<QQuickItem*>(QStringLiteral("rowZoomFactor"));
        QVERIFY(zoomSlider && stepSlider && trackingSeg && followSwitch && invertSwitch && grayscaleSwitch
                && reducedSwitch && zoomRow);

        zoomSlider->setProperty("value", 250.0);
        QVERIFY(QMetaObject::invokeMethod(zoomSlider, "moved"));
        QTRY_VERIFY(std::abs(ctrl.zoomFactor() - 2.5) < 0.01);
        QCOMPARE(zoomRow->property("modified").toBool(), true);

        QVERIFY(QMetaObject::invokeMethod(trackingSeg, "_step", Q_ARG(int, 1)));
        QTRY_COMPARE(ctrl.zoomTracking(), QStringLiteral("proportional"));
        QCOMPARE(trackingSeg->property("value").toString(), QStringLiteral("proportional"));

        invertSwitch->setProperty("checked", true);
        QVERIFY(QMetaObject::invokeMethod(invertSwitch, "toggled"));
        QTRY_COMPARE(ctrl.invertColors(), true);

        grayscaleSwitch->setProperty("checked", true);
        QVERIFY(QMetaObject::invokeMethod(grayscaleSwitch, "toggled"));
        QTRY_COMPARE(ctrl.grayscale(), true);

        reducedSwitch->setProperty("checked", true);
        QVERIFY(QMetaObject::invokeMethod(reducedSwitch, "toggled"));
        QTRY_COMPARE(ctrl.reducedMotion(), true);

        // Row reset restores single field and keeps Binding alive.
        QVERIFY(QMetaObject::invokeMethod(zoomRow, "reset"));
        QTRY_VERIFY(std::abs(ctrl.zoomFactor() - 1.0) < 0.01);
        QTRY_COMPARE(qRound(zoomSlider->property("value").toReal()), 100);

        // Discard restores all fields and re-syncs controls.
        ctrl.discard();
        QTRY_COMPARE(ctrl.zoomTracking(), QStringLiteral("centered"));
        QTRY_COMPARE(trackingSeg->property("value").toString(), QStringLiteral("centered"));
        QTRY_COMPARE(invertSwitch->property("checked").toBool(), false);
        QTRY_COMPARE(grayscaleSwitch->property("checked").toBool(), false);
        QTRY_COMPARE(reducedSwitch->property("checked").toBool(), false);

        host.captureShots(QStringLiteral("accessibility"));
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyNoWarnings();
    }

    void appearancePage()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        AppearancePageController ctrl(QStringLiteral("phosphor:appearance"), &store);
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("AppearancePage.qml"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }

        const QStringList anchors = manifestAnchorsForPage(QStringLiteral("appearance"));
        QCOMPARE(anchors.size(), 4);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(920);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(520);
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* fontCombo = host.page->findChild<QQuickItem*>(QStringLiteral("fixedWidthFontCombo"));
        auto* sizeSpin = host.page->findChild<QQuickItem*>(QStringLiteral("monoFontSizeSpin"));
        auto* subpixelCombo = host.page->findChild<QQuickItem*>(QStringLiteral("subpixelRenderingCombo"));
        auto* hintingCombo = host.page->findChild<QQuickItem*>(QStringLiteral("fontHintingCombo"));
        auto* iconCombo = host.page->findChild<QQuickItem*>(QStringLiteral("iconThemeCombo"));
        auto* portalCombo = host.page->findChild<QQuickItem*>(QStringLiteral("portalColorSchemeCombo"));
        QVERIFY(fontCombo && sizeSpin && subpixelCombo && hintingCombo && iconCombo && portalCombo);

        verifyRightAlignedWiderPopup(fontCombo);
        if (QTest::currentTestFailed()) {
            return;
        }
        verifyRightAlignedWiderPopup(iconCombo);
        if (QTest::currentTestFailed()) {
            return;
        }

        // Fixed-width font list includes only scalable fixed-pitch families, never proportional or bitmap cursor fonts.
        const QStringList fixedFonts = ctrl.availableFixedWidthFonts();
        QVERIFY(!fixedFonts.contains(QStringLiteral("Noto Sans")));
        QVERIFY(!fixedFonts.contains(QStringLiteral("Manrope")));
        for (const QString& family : fixedFonts) {
            QVERIFY2(QFontDatabase::isFixedPitch(family), qPrintable(family + QStringLiteral(" is not fixed-pitch")));
            QVERIFY2(QFontDatabase::isScalable(family), qPrintable(family + QStringLiteral(" is not scalable")));
            const QString lower = family.toLower();
            QVERIFY2(!lower.endsWith(QLatin1String(".pcf")) && !lower.endsWith(QLatin1String(".pcf.gz"))
                         && !lower.endsWith(QLatin1String(".bdf")) && !lower.endsWith(QLatin1String(".bdf.gz"))
                         && !lower.contains(QLatin1String("cursor")),
                     qPrintable(family + QStringLiteral(" is a bitmap or cursor font")));
        }

        const QStringList comboModel = fontCombo->property("model").toStringList();
        QVERIFY(!comboModel.isEmpty());
        QVERIFY(!comboModel.contains(QStringLiteral("Noto Sans")));
        QVERIFY(!comboModel.contains(QStringLiteral("Manrope")));
        for (const QString& entry : comboModel) {
            QVERIFY2(!entry.toLower().contains(QLatin1String(".pcf")), qPrintable(entry));
        }

        // Dynamic model addition keeps combo synced when controller changes externally.
        ctrl.setFixedWidthFont(QStringLiteral("CustomTestMono"));
        QTRY_COMPARE(fontCombo->property("displayText").toString(), QStringLiteral("CustomTestMono"));
        QVERIFY(fontCombo->property("model").toStringList().contains(QStringLiteral("CustomTestMono")));

        // Uncommitted spin editor text is reset by discard() while preserving reactive binding.
        QQuickItem* editor = sizeSpin->property("contentItem").value<QQuickItem*>();
        QVERIFY(editor != nullptr);
        sizeSpin->forceActiveFocus();
        editor->setProperty("text", QStringLiteral("29"));
        ctrl.discard();
        QTRY_COMPARE(editor->property("text").toString(), QStringLiteral("10"));
        ctrl.setFixedWidthFontSize(14);
        QTRY_COMPARE(sizeSpin->property("value").toInt(), 14);
        QTRY_COMPARE(editor->property("text").toString(), QStringLiteral("14"));

        // Activating combo updates controller; resetToDefaults restores it.
        QVERIFY(QMetaObject::invokeMethod(subpixelCombo, "activated", Q_ARG(int, 2)));
        QTRY_COMPARE(ctrl.subpixelRendering(), QStringLiteral("grayscale"));
        QCOMPARE(subpixelCombo->property("currentIndex").toInt(), 2);

        QVERIFY(QMetaObject::invokeMethod(portalCombo, "activated", Q_ARG(int, 1)));
        QTRY_COMPARE(ctrl.portalColorScheme(), QStringLiteral("dark"));

        ctrl.resetToDefaults();
        QTRY_COMPARE(subpixelCombo->property("currentIndex").toInt(), 0);
        QTRY_COMPARE(portalCombo->property("currentIndex").toInt(), 0);
        QTRY_COMPARE(sizeSpin->property("value").toInt(), 10);

        host.captureShots(QStringLiteral("appearance"));
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyNoWarnings();
    }

    void cursorPage()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        CursorPageController ctrl(QStringLiteral("phosphor:cursor"), &store, nullptr);
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("CursorPage.qml"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }

        const QStringList anchors = manifestAnchorsForPage(QStringLiteral("cursor"));
        QCOMPARE(anchors.size(), 6);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(920);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(520);
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* themeCombo = host.page->findChild<QQuickItem*>(QStringLiteral("cursorThemeCombo"));
        auto* sizeSpin = host.page->findChild<QQuickItem*>(QStringLiteral("cursorSizeSpin"));
        auto* hideTypingSwitch = host.page->findChild<QQuickItem*>(QStringLiteral("hideWhenTypingSwitch"));
        auto* hideInactiveSpin = host.page->findChild<QQuickItem*>(QStringLiteral("hideInactiveSpin"));
        auto* hwCombo = host.page->findChild<QQuickItem*>(QStringLiteral("hardwarePolicyCombo"));
        auto* shakeSwitch = host.page->findChild<QQuickItem*>(QStringLiteral("shakeToFindSwitch"));
        QVERIFY(themeCombo && sizeSpin && hideTypingSwitch && hideInactiveSpin && hwCombo && shakeSwitch);

        verifyRightAlignedWiderPopup(themeCombo);
        if (QTest::currentTestFailed()) {
            return;
        }
        verifyRightAlignedWiderPopup(hwCombo);
        if (QTest::currentTestFailed()) {
            return;
        }

        // Verify custom "Off" text, stable implicitWidth, and safe valueFromText parsing.
        QCOMPARE(hideInactiveSpin->property("value").toInt(), 0);
        QCOMPARE(hideInactiveSpin->property("displayText").toString(), QStringLiteral("Off"));
        QCOMPARE(hideInactiveSpin->property("suffix").toString(), QString());
        const qreal widthAtZero = hideInactiveSpin->implicitWidth();

        ctrl.setHideAfterInactiveMs(1500);
        QTRY_COMPARE(hideInactiveSpin->property("value").toInt(), 1500);
        QCOMPARE(hideInactiveSpin->property("suffix").toString(), QStringLiteral("ms"));
        QVERIFY2(std::abs(hideInactiveSpin->implicitWidth() - widthAtZero) < 0.5,
                 qPrintable(QStringLiteral("SpinBox width jumped between 0 (%1) and 1500 (%2)")
                                .arg(widthAtZero)
                                .arg(hideInactiveSpin->implicitWidth())));

        // Invalid text in valueFromText does not throw or warn; returns current value.
        const QLocale loc = hideInactiveSpin->property("locale").toLocale();
        QJSValue valueFromTextFn = hideInactiveSpin->property("valueFromText").value<QJSValue>();
        QVERIFY(valueFromTextFn.isCallable());
        const QJSValue jsLocale = host.engine.toScriptValue(loc);
        const QJSValue invalidRes = valueFromTextFn.call({QJSValue(QStringLiteral("not-a-number")), jsLocale});
        QVERIFY(!invalidRes.isError());
        QCOMPARE(invalidRes.toInt(), 1500);
        const QJSValue offRes = valueFromTextFn.call({QJSValue(QStringLiteral("Off")), jsLocale});
        QVERIFY(!offRes.isError());
        QCOMPARE(offRes.toInt(), 0);
        const QJSValue msRes = valueFromTextFn.call({QJSValue(QStringLiteral("2500 ms")), jsLocale});
        QVERIFY(!msRes.isError());
        QCOMPARE(msRes.toInt(), 2500);

        // Committing invalid text through the editor reverts the displayed text to displayText.
        QQuickItem* hideEditor = hideInactiveSpin->property("contentItem").value<QQuickItem*>();
        QVERIFY(hideEditor != nullptr);
        hideInactiveSpin->forceActiveFocus();
        hideEditor->setProperty("text", QStringLiteral("not-a-number"));
        QVERIFY(QMetaObject::invokeMethod(hideEditor, "editingFinished"));
        QTRY_COMPARE(hideInactiveSpin->property("value").toInt(), 1500);
        QTRY_COMPARE(hideEditor->property("text").toString(), hideInactiveSpin->property("displayText").toString());

        // Uncommitted text in editor resets cleanly on discard() while keeping reactive binding.
        hideEditor->setProperty("text", QStringLiteral("bogus"));
        ctrl.discard();
        QTRY_COMPARE(hideInactiveSpin->property("value").toInt(), 0);
        QTRY_COMPARE(hideEditor->property("text").toString(), QStringLiteral("Off"));
        ctrl.setHideAfterInactiveMs(500);
        QTRY_COMPARE(hideEditor->property("text").toString(), QStringLiteral("500"));

        // Dynamic theme model resyncs when an unknown theme is staged.
        ctrl.setTheme(QStringLiteral("CustomCursorTheme"));
        QTRY_COMPARE(themeCombo->property("displayText").toString(), QStringLiteral("CustomCursorTheme"));

        ctrl.resetToDefaults();
        QTRY_COMPARE(hideInactiveSpin->property("value").toInt(), 0);
        QTRY_COMPARE(themeCombo->property("currentIndex").toInt(), 0);

        host.captureShots(QStringLiteral("cursor"));
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyNoWarnings();
    }

    void xwaylandPage()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        XwaylandPageController ctrl(QStringLiteral("phosphor:xwayland"), &store);
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("XwaylandPage.qml"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }

        const QStringList anchors = manifestAnchorsForPage(QStringLiteral("xwayland"));
        QCOMPARE(anchors.size(), 2);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(920);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(520);
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* notice = host.page->findChild<QQuickItem*>(QStringLiteral("xwaylandRestartNotice"));
        auto* enabledSwitch = host.page->findChild<QQuickItem*>(QStringLiteral("xwaylandEnabledSwitch"));
        auto* scaleCombo = host.page->findChild<QQuickItem*>(QStringLiteral("xwaylandScaleModeCombo"));
        QVERIFY(notice && enabledSwitch && scaleCombo);

        verifyRightAlignedWiderPopup(scaleCombo);
        if (QTest::currentTestFailed()) {
            return;
        }

        QCOMPARE(notice->isVisible(), false);
        enabledSwitch->setProperty("checked", false);
        QVERIFY(QMetaObject::invokeMethod(enabledSwitch, "toggled"));
        QTRY_COMPARE(ctrl.enabled(), false);
        QTRY_COMPARE(notice->isVisible(), true);

        QVERIFY(QMetaObject::invokeMethod(scaleCombo, "activated", Q_ARG(int, 2)));
        QTRY_COMPARE(ctrl.scaleMode(), QStringLiteral("unscaled"));
        QCOMPARE(scaleCombo->property("currentIndex").toInt(), 2);

        ctrl.discard();
        QTRY_COMPARE(enabledSwitch->property("checked").toBool(), true);
        QTRY_COMPARE(notice->isVisible(), false);
        QTRY_COMPARE(scaleCombo->property("currentIndex").toInt(), 0);

        host.captureShots(QStringLiteral("xwayland"));
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyNoWarnings();
    }

    void pluginsPage()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        PluginsPageController ctrl(QStringLiteral("phosphor:plugins"), &store, nullptr);
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("PluginsPage.qml"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }

        const QStringList anchors = manifestAnchorsForPage(QStringLiteral("plugins"));
        QCOMPARE(anchors.size(), 5);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(920);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(520);
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* col = host.page->findChild<QQuickItem*>(QStringLiteral("pageColumn"));
        auto* pathField = host.page->findChild<QQuickItem*>(QStringLiteral("pluginPathField"));
        auto* addPathBtn = host.page->findChild<QQuickItem*>(QStringLiteral("addPluginPathButton"));
        auto* disableField = host.page->findChild<QQuickItem*>(QStringLiteral("disablePluginIdField"));
        auto* disableBtn = host.page->findChild<QQuickItem*>(QStringLiteral("disablePluginButton"));
        auto* timeoutSpin = host.page->findChild<QQuickItem*>(QStringLiteral("pluginTimeoutSpin"));
        auto* memorySpin = host.page->findChild<QQuickItem*>(QStringLiteral("pluginMemorySpin"));
        auto* defaultNote = host.page->findChild<QQuickItem*>(QStringLiteral("defaultPathsNote"));
        QVERIFY(col && pathField && addPathBtn && disableField && disableBtn && timeoutSpin && memorySpin
                && defaultNote);

        // Verify responsive clamping at narrow width (520 px): fields stay strictly inside pageColumn.
        QVERIFY(pathField->width() > 0 && pathField->width() < col->width());
        QVERIFY(disableField->width() > 0 && disableField->width() < col->width());

        // Add & remove search path through TextField + Button.
        QCOMPARE(defaultNote->isVisible(), true);
        pathField->setProperty("text", QStringLiteral("/opt/custom/plugins"));
        QVERIFY(QMetaObject::invokeMethod(pathField, "textEdited"));
        QTRY_COMPARE(addPathBtn->isEnabled(), true);
        QVERIFY(QMetaObject::invokeMethod(addPathBtn, "clicked"));
        QTRY_COMPARE(ctrl.paths().size(), 1);
        QCOMPARE(ctrl.paths().first(), QStringLiteral("/opt/custom/plugins"));
        QTRY_COMPARE(defaultNote->isVisible(), false);
        QCOMPARE(pathField->property("text").toString(), QString());

        // Add disabled plugin through TextField + Button.
        disableField->setProperty("text", QStringLiteral("noisy-plugin"));
        QVERIFY(QMetaObject::invokeMethod(disableField, "textEdited"));
        QTRY_COMPARE(disableBtn->isEnabled(), true);
        QVERIFY(QMetaObject::invokeMethod(disableBtn, "clicked"));
        QTRY_COMPARE(ctrl.disabled().size(), 1);
        QCOMPARE(ctrl.disabled().first(), QStringLiteral("noisy-plugin"));

        // Focused TextField draft resyncs cleanly on discard().
        pathField->forceActiveFocus();
        pathField->setProperty("text", QStringLiteral("/tmp/unsaved"));
        QVERIFY(QMetaObject::invokeMethod(pathField, "textEdited"));
        QQuickItem* timeoutEditor = timeoutSpin->property("contentItem").value<QQuickItem*>();
        QVERIFY(timeoutEditor != nullptr);
        timeoutEditor->setProperty("text", QStringLiteral("999"));
        ctrl.discard();
        QTRY_COMPARE(pathField->property("text").toString(), QString());
        QTRY_COMPARE(timeoutEditor->property("text").toString(), QStringLiteral("100"));
        QTRY_COMPARE(ctrl.paths().size(), 0);
        QTRY_COMPARE(ctrl.disabled().size(), 0);

        // Reactive SpinBox binding still works after discard().
        ctrl.setTimeoutMs(250);
        QTRY_COMPARE(timeoutEditor->property("text").toString(), QStringLiteral("250"));
        ctrl.resetToDefaults();
        QTRY_COMPARE(timeoutEditor->property("text").toString(), QStringLiteral("100"));

        host.captureShots(QStringLiteral("plugins"));
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyNoWarnings();
    }

    void compatibilityPage()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        CompatibilityPageController ctrl(QStringLiteral("phosphor:compatibility"), &store, nullptr);
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("CompatibilityPage.qml"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }

        const QStringList anchors = manifestAnchorsForPage(QStringLiteral("compatibility"));
        QCOMPARE(anchors.size(), 7);
        host.verifyAnchors(anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(920);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyCentered(520);
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* gpuCombo = host.page->findChild<QQuickItem*>(QStringLiteral("primaryGpuCombo"));
        auto* scanoutSwitch = host.page->findChild<QQuickItem*>(QStringLiteral("directScanoutSwitch"));
        auto* syncSwitch = host.page->findChild<QQuickItem*>(QStringLiteral("explicitSyncSwitch"));
        auto* vfrSwitch = host.page->findChild<QQuickItem*>(QStringLiteral("vfrIdleSwitch"));
        auto* watchSwitch = host.page->findChild<QQuickItem*>(QStringLiteral("configWatchReloadSwitch"));
        auto* validateBtn = host.page->findChild<QQuickItem*>(QStringLiteral("validateConfigButton"));
        auto* validationBanner = host.page->findChild<QQuickItem*>(QStringLiteral("validationBanner"));
        auto* ioBanner = host.page->findChild<QQuickItem*>(QStringLiteral("ioBanner"));
        QVERIFY(gpuCombo && scanoutSwitch && syncSwitch && vfrSwitch && watchSwitch && validateBtn && validationBanner
                && ioBanner);

        verifyRightAlignedWiderPopup(gpuCombo);
        if (QTest::currentTestFailed()) {
            return;
        }

        // Dynamic gpuOptions resync when staging a custom device node.
        ctrl.setPrimaryGpu(QStringLiteral("/dev/dri/card9"));
        QTRY_COMPARE(gpuCombo->property("displayText").toString(), QStringLiteral("/dev/dri/card9"));

        vfrSwitch->setProperty("checked", true);
        QVERIFY(QMetaObject::invokeMethod(vfrSwitch, "toggled"));
        QTRY_COMPARE(ctrl.vfrIdle(), true);

        // Validate button shows validation banner.
        QCOMPARE(validationBanner->isVisible(), false);
        QVERIFY(QMetaObject::invokeMethod(validateBtn, "clicked"));
        QTRY_COMPARE(validationBanner->isVisible(), true);
        QCOMPARE(validationBanner->property("kind").toString(), QStringLiteral("success"));

        // Export action shows dismissable ioBanner.
        const QString exportPath = dir.filePath(QStringLiteral("exported.json"));
        QVERIFY(ctrl.exportConfigToFile(exportPath));
        QTRY_COMPARE(ioBanner->isVisible(), true);
        QCOMPARE(ioBanner->property("kind").toString(), QStringLiteral("success"));
        QVERIFY(QMetaObject::invokeMethod(ioBanner, "dismissed"));
        QTRY_COMPARE(ioBanner->isVisible(), false);

        ctrl.discard();
        QTRY_COMPARE(vfrSwitch->property("checked").toBool(), false);
        QTRY_COMPARE(gpuCombo->property("currentIndex").toInt(), 0);

        host.captureShots(QStringLiteral("compatibility"));
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyNoWarnings();
    }

    void aboutPage()
    {
        AboutPageController ctrl(QStringLiteral("phosphor:about"));
        PhosphorControl::ApplicationController app;

        // 1. Host window without showWhatsNew(): row stays hidden, dark and light themes render with matching surface.
        {
            PageHost host;
            host.load(QStringLiteral("AboutPage.qml"), &ctrl, &app, 800, 960);
            if (QTest::currentTestFailed()) {
                return;
            }
            host.page->setProperty("openLinksExternally", false);

            QCOMPARE(host.page->objectName(), QStringLiteral("phosphorAboutPage"));
            QCOMPARE(host.page->property("appName").toString(), QStringLiteral("Phosphor"));
            QCOMPARE(host.page->property("appIcon").toString(), QStringLiteral("phosphor"));
            QCOMPARE(host.page->property("appVersion").toString(), QStringLiteral("Version ") + ctrl.version());
            QCOMPARE(host.page->property("license").toString(), QStringLiteral("GPL-3.0-or-later"));
            QCOMPARE(host.page->property("copyright").toString(), QStringLiteral("© 2026 Phosphor Works Team"));

            QVERIFY(host.page->findChild<QQuickItem*>(QStringLiteral("aboutLinksSection")) != nullptr);
            QVERIFY(host.page->findChild<QQuickItem*>(QStringLiteral("aboutCreditsSection")) != nullptr);
            QVERIFY(host.page->findChild<QQuickItem*>(QStringLiteral("aboutSystemGroup")) != nullptr);

            auto* whatsNewRow = host.page->findChild<QQuickItem*>(QStringLiteral("linkRowWhatsNew"));
            QVERIFY(whatsNewRow != nullptr);
            QCOMPARE(whatsNewRow->isVisible(), false);

            auto* creditsStack = host.page->findChild<QQuickItem*>(QStringLiteral("creditsStack"));
            QVERIFY(creditsStack != nullptr);
            QVERIFY(!creditsStack->property("text").toString().contains(QLatin1String("Kirigami")));

            // Verify all 5 external links emit linkActivated with the expected URLs.
            QSignalSpy linkSpy(host.page, SIGNAL(linkActivated(QString, QString)));
            QVERIFY(linkSpy.isValid());
            const QList<QPair<QString, QString>> expectedLinks{
                {QStringLiteral("linkRowGithubButton"), QStringLiteral("https://github.com/phosphorworks/Phosphor")},
                {QStringLiteral("linkRowIssuesButton"),
                 QStringLiteral("https://github.com/phosphorworks/Phosphor/issues/new")},
                {QStringLiteral("linkRowDiscordButton"), QStringLiteral("https://discord.gg/9CQzAptdJ5")},
                {QStringLiteral("linkRowDocsButton"), QStringLiteral("https://phosphor-works.org/phosphor/")},
                {QStringLiteral("linkRowReleasesButton"),
                 QStringLiteral("https://github.com/phosphorworks/Phosphor/releases")},
            };
            for (const auto& [btnName, url] : expectedLinks) {
                auto* btn = host.page->findChild<QQuickItem*>(btnName);
                QVERIFY2(btn != nullptr, qPrintable(btnName));
                QVERIFY2(QMetaObject::invokeMethod(btn, "clicked"), qPrintable(btnName));
            }
            QCOMPARE(linkSpy.count(), expectedLinks.size());
            for (qsizetype i = 0; i < expectedLinks.size(); ++i) {
                QCOMPARE(linkSpy.at(i).at(1).toString(), expectedLinks.at(i).second);
            }

            // Render both dark and light schemes and verify the background follows Theme.surface (no black light mode).
            const QString aboutShotDir = qEnvironmentVariable("PHOSPHOR_ABOUT_SHOT_DIR");
            if (!aboutShotDir.isEmpty()) {
                QVERIFY(QDir().mkpath(aboutShotDir));
            }

            for (const QString& scheme : {QStringLiteral("dark"), QStringLiteral("light")}) {
                host.theme->setProperty("scheme", scheme);
                QTRY_COMPARE(host.theme->property("dark").toBool(), scheme == QLatin1String("dark"));
                const QColor surface = host.theme->property("surface").value<QColor>();
                QTRY_COMPARE(host.window->color(), surface);
                PageHost::polishAll(host.window->contentItem());
                QSignalSpy frameSwapped(host.window.get(), &QQuickWindow::afterSynchronizing);
                host.window->requestUpdate();
                QTRY_VERIFY(frameSwapped.count() >= 1);
                const QImage img = host.window->grabWindow();
                QVERIFY(!img.isNull());
                const QPointF pageScenePt = host.page->mapToScene(QPointF(host.page->width() - 8.0, 8.0));
                const QPoint pagePx(qRound(pageScenePt.x() * img.devicePixelRatio()),
                                    qRound(pageScenePt.y() * img.devicePixelRatio()));
                QVERIFY(img.rect().contains(pagePx));
                const QColor pageSample = img.pixelColor(pagePx);
                if (scheme == QLatin1String("light")) {
                    QVERIFY2(pageSample.lightnessF() > 0.7,
                             qPrintable(QStringLiteral("Expected light AboutPage surface in light mode, got %1")
                                            .arg(pageSample.name())));
                } else {
                    QVERIFY2(pageSample.lightnessF() < 0.3,
                             qPrintable(QStringLiteral("Expected dark AboutPage surface in dark mode, got %1")
                                            .arg(pageSample.name())));
                }
                if (!aboutShotDir.isEmpty()) {
                    const QString outPath = QDir(aboutShotDir).filePath(QStringLiteral("about_%1.png").arg(scheme));
                    QVERIFY2(img.save(outPath),
                             qPrintable(QStringLiteral("Failed to save AboutPage screenshot: %1").arg(outPath)));
                }
            }

            host.verifyNoWarnings();
        }

        // 2. Host window with showWhatsNew(), showToast(), and whatsNew: What is new row, unseen badge, and safe URL
        // refusal toast.
        {
            MockWhatsNew whatsNew;
            QStringList warnings;
            QQmlEngine engine;
            QObject::connect(&engine, &QQmlEngine::warnings, &engine, [&warnings](const QList<QQmlError>& list) {
                for (const QQmlError& error : list) {
                    warnings.append(error.toString());
                }
            });

            QQmlComponent hostComp(&engine);
            hostComp.setData(
                QByteArrayLiteral(
                    "import QtQuick\n"
                    "import Phosphor.Design\n"
                    "import org.phosphor.compositor.controlmodule\n"
                    "Window {\n"
                    "    id: win\n"
                    "    required property QtObject pageController\n"
                    "    required property QtObject settingsApp\n"
                    "    required property QtObject whatsNew\n"
                    "    property int whatsNewCalls: 0\n"
                    "    property string lastToast: \"\"\n"
                    "    property alias page: pageLoader.item\n"
                    "    function showWhatsNew(): void { whatsNewCalls += 1; }\n"
                    "    function showToast(msg: string): void { lastToast = msg; }\n"
                    "    width: 800\n"
                    "    height: 960\n"
                    "    color: Theme.surface\n"
                    "    Component.onCompleted: {\n"
                    "        Theme.followDesktop = false;\n"
                    "        Theme.scheme = \"dark\";\n"
                    "        Motion.reduced = true;\n"
                    "        Motion.slow = 0;\n"
                    "    }\n"
                    "    Loader {\n"
                    "        id: pageLoader\n"
                    "        anchors.fill: parent\n"
                    "        anchors.margins: Metrics.pageMargin\n"
                    "        Component.onCompleted: {\n"
                    "            setSource(\"qrc:/qt/qml/org/phosphor/compositor/controlmodule/qml/AboutPage.qml\", {\n"
                    "                \"controller\": win.pageController,\n"
                    "                \"settingsApp\": win.settingsApp,\n"
                    "                \"openLinksExternally\": false\n"
                    "            });\n"
                    "        }\n"
                    "    }\n"
                    "}\n"),
                QUrl(QStringLiteral("qrc:/test_about_whatsnew_host.qml")));
            QVERIFY2(hostComp.status() == QQmlComponent::Ready, qPrintable(hostComp.errorString()));

            std::unique_ptr<QObject> winObj(hostComp.createWithInitialProperties({
                {QStringLiteral("pageController"), QVariant::fromValue<QObject*>(&ctrl)},
                {QStringLiteral("settingsApp"), QVariant::fromValue<QObject*>(&app)},
                {QStringLiteral("whatsNew"), QVariant::fromValue<QObject*>(&whatsNew)},
            }));
            QVERIFY2(winObj != nullptr, qPrintable(hostComp.errorString()));
            auto* win = qobject_cast<QQuickWindow*>(winObj.get());
            QVERIFY(win != nullptr);
            win->show();
            QVERIFY(QTest::qWaitForWindowExposed(win));

            QQuickItem* page = nullptr;
            QTRY_VERIFY((page = win->property("page").value<QQuickItem*>()) != nullptr);

            auto* whatsNewRow = page->findChild<QQuickItem*>(QStringLiteral("linkRowWhatsNew"));
            auto* badge = page->findChild<QQuickItem*>(QStringLiteral("whatsNewUnseenBadge"));
            auto* whatsNewBtn = page->findChild<QQuickItem*>(QStringLiteral("whatsNewButton"));
            QVERIFY(whatsNewRow && badge && whatsNewBtn);
            QCOMPARE(whatsNewRow->isVisible(), true);
            QCOMPARE(badge->isVisible(), true);

            QVERIFY(QMetaObject::invokeMethod(whatsNewBtn, "clicked"));
            QCOMPARE(win->property("whatsNewCalls").toInt(), 1);

            whatsNew.setHasUnseen(false);
            QCOMPARE(badge->isVisible(), false);

            QTest::ignoreMessage(QtWarningMsg,
                                 QRegularExpression(QStringLiteral("refusing to open non-http\\(s\\) URL")));
            QVERIFY(QMetaObject::invokeMethod(page, "_openSafeLink", Q_ARG(QString, QStringLiteral("bad")),
                                              Q_ARG(QString, QStringLiteral("file:///etc/passwd"))));
            QCOMPARE(win->property("lastToast").toString(), QStringLiteral("Cannot open this link"));
            QVERIFY2(warnings.isEmpty(),
                     qPrintable(QStringLiteral("QML warnings:\n") + warnings.join(QLatin1Char('\n'))));
        }
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    qputenv("QSG_RHI_BACKEND", "software");
    QQuickStyle::setStyle(QStringLiteral("Phosphor.Style"));
    QGuiApplication app(argc, argv);
    TestPhase14ControlModuleWave1Pages tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase14_control_module_wave1_pages.moc"
