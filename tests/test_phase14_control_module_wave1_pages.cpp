// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <accessibilitypagecontroller.h>
#include <appearancepagecontroller.h>
#include <phosphorconfigstore.h>

#include <PhosphorControl/ApplicationController.h>

#include <QColor>
#include <QDir>
#include <QFile>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QImage>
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
            QStringLiteral("AccessibilityPage.qml"), QStringLiteral("AppearancePage.qml"),

            QStringLiteral("ChoiceRow.qml"),         QStringLiteral("PageRow.qml"),
            QStringLiteral("SliderRow.qml"),         QStringLiteral("SwitchRow.qml"),
            QStringLiteral("ValueList.qml"),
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
        AccessibilityPageController ctrl(QStringLiteral("phosphor:accessibility"), &store);
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("AccessibilityPage.qml"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }

        const QStringList anchors = manifestAnchorsForPage(QStringLiteral("accessibility"));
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

        const auto item = [&host](const char* name) {
            return host.page->findChild<QQuickItem*>(QLatin1String(name));
        };
        QQuickItem* const zoomSlider = item("zoomFactorControl");
        QQuickItem* const stepSlider = item("zoomStepControl");
        QQuickItem* const tracking = item("zoomTrackingControl");
        QQuickItem* const filter = item("colorFilterControl");
        QQuickItem* const reducedSwitch = item("reducedMotionControl");
        QVERIFY(zoomSlider && stepSlider && tracking && filter && reducedSwitch);
        const auto isModified = [&item](const char* row) {
            return item(row)->property("modified").toBool();
        };

        // The range of the story. The word "Off" shows only with no zoom.
        QCOMPARE(zoomSlider->property("from").toReal(), 100.0);
        QCOMPARE(zoomSlider->property("to").toReal(), 1600.0);
        QCOMPARE(zoomSlider->property("stepSize").toReal(), 25.0);
        QCOMPARE(stepSlider->property("from").toReal(), 5.0);
        QCOMPARE(stepSlider->property("to").toReal(), 400.0);
        QCOMPARE(stepSlider->property("stepSize").toReal(), 5.0);
        for (const char* row :
             {"zoomFactorRow", "zoomStepRow", "zoomTrackingRow", "colorFilterRow", "reducedMotionRow"}) {
            QVERIFY2(!isModified(row), row);
        }

        zoomSlider->setProperty("value", 250.0);
        QVERIFY(QMetaObject::invokeMethod(zoomSlider, "moved"));
        QCOMPARE(ctrl.zoomFactor(), 2.5);
        QVERIFY(isModified("zoomFactorRow"));
        stepSlider->setProperty("value", 50.0);
        QVERIFY(QMetaObject::invokeMethod(stepSlider, "moved"));
        QCOMPARE(ctrl.zoomStep(), 0.5);

        // "Off" keeps the kind of the tracking in the file.
        QVERIFY(QMetaObject::invokeMethod(tracking, "picked", Q_ARG(QVariant, QStringLiteral("push"))));
        QCOMPARE(ctrl.pointerTracking(), QStringLiteral("push"));
        QCOMPARE(tracking->property("value").toString(), QStringLiteral("push"));
        ctrl.apply();
        QVERIFY(QMetaObject::invokeMethod(tracking, "picked", Q_ARG(QVariant, QStringLiteral("proportional"))));
        QVERIFY(QMetaObject::invokeMethod(tracking, "picked", Q_ARG(QVariant, QStringLiteral("off"))));
        QCOMPARE(tracking->property("value").toString(), QStringLiteral("off"));
        QVERIFY(QMetaObject::invokeMethod(filter, "picked", Q_ARG(QVariant, QStringLiteral("invertedGrayscale"))));
        QCOMPARE(filter->property("value").toString(), QStringLiteral("invertedGrayscale"));
        QVERIFY(QMetaObject::invokeMethod(reducedSwitch, "toggle"));
        QVERIFY(QMetaObject::invokeMethod(reducedSwitch, "toggled"));
        QCOMPARE(ctrl.reducedMotion(), true);
        ctrl.apply();
        QJsonObject saved;
        QString error;
        QVERIFY(store.readSectionObject(QStringLiteral("accessibility"), saved, error));
        QCOMPARE(saved,
                 (QJsonObject{{QLatin1String("zoom"), 2.5},
                              {QLatin1String("zoomStep"), 0.5},
                              {QLatin1String("zoomTracking"), QStringLiteral("push")},
                              {QLatin1String("followPointer"), false},
                              {QLatin1String("invertColors"), true},
                              {QLatin1String("grayscale"), true},
                              {QLatin1String("reducedMotion"), true}}));

        // The button of a row takes only that row back, and the control follows.
        QVERIFY(QMetaObject::invokeMethod(item("zoomFactorRow"), "reset"));
        QCOMPARE(ctrl.zoomFactor(), 1.0);
        QCOMPARE(zoomSlider->property("value").toReal(), 100.0);
        QVERIFY(isModified("zoomStepRow"));
        ctrl.discard();
        QCOMPARE(zoomSlider->property("value").toReal(), 250.0);
        for (const char* row :
             {"zoomFactorRow", "zoomStepRow", "zoomTrackingRow", "colorFilterRow", "reducedMotionRow"}) {
            QVERIFY2(isModified(row), row);
            QVERIFY(QMetaObject::invokeMethod(item(row), "reset"));
            QVERIFY2(!isModified(row), row);
        }
        QCOMPARE(tracking->property("value").toString(), QStringLiteral("centered"));
        QCOMPARE(filter->property("value").toString(), QStringLiteral("none"));
        QCOMPARE(reducedSwitch->property("checked").toBool(), false);

        // A value between two steps shows as it is, and the file keeps it.
        ctrl.setZoomFactor(1.1);
        QCOMPARE(zoomSlider->property("value").toReal(), 110.0);
        QCOMPARE(ctrl.zoomFactor(), 1.1);
        const auto shownText = [](QQuickItem* slider) {
            QVariant text;
            QMetaObject::invokeMethod(slider, "_text", Q_RETURN_ARG(QVariant, text),
                                      Q_ARG(QVariant, slider->property("value")));
            return text.toString();
        };
        ctrl.setZoomFactor(1.004);
        ctrl.setZoomStep(0.075);
        QCOMPARE(shownText(zoomSlider), QLocale().toString(100.4, 'f', 1));
        QCOMPARE(shownText(stepSlider), QLocale().toString(7.5, 'f', 1));
        QVERIFY(isModified("zoomFactorRow") && isModified("zoomStepRow"));
        ctrl.resetToDefaults();
        QCOMPARE(shownText(zoomSlider), QStringLiteral("Off"));
        QCOMPARE(shownText(stepSlider), QStringLiteral("25"));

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
