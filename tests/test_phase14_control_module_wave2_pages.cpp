// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <decorationspagecontroller.h>
#include <effectspagecontroller.h>
#include <gesturespagecontroller.h>
#include <phosphorconfigstore.h>
#include <privacypagecontroller.h>
#include <sessionpagecontroller.h>
#include <startupdomain.h>
#include <workspacespagecontroller.h>

#include <PhosphorControl/ApplicationController.h>
#include <PhosphorControl/ModuleMetadata.h>

#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLocale>
#include <QMetaObject>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlError>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRectF>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>
#include <QVariant>
#include <QVariantMap>
#include <QtQml/QQmlExtensionPlugin>

#include <cmath>
#include <memory>
#include <utility>

Q_IMPORT_QML_PLUGIN(Phosphor_SettingsPlugin)
Q_IMPORT_QML_PLUGIN(Phosphor_DesignPlugin)
Q_IMPORT_QML_PLUGIN(Phosphor_StylePlugin)
Q_IMPORT_QML_PLUGIN(org_phosphor_controlPlugin)
Q_IMPORT_QML_PLUGIN(org_phosphor_compositor_controlmodulePlugin)

using namespace Phosphor::ControlModule;

namespace {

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

struct PageHost
{
    // Declared BEFORE engine so QQmlEngine is torn down while warnings is still alive.
    QStringList warnings;
    QQmlEngine engine;
    std::unique_ptr<QObject> windowObj;
    QQuickWindow* window = nullptr;
    QQuickItem* page = nullptr;

    void load(const QString& qmlTypeName, QObject* controller, PhosphorControl::ApplicationController* app,
              int width = 800, int height = 640, const QString& scheme = QStringLiteral("dark"),
              bool wrapWithPageMargin = false)
    {
        QObject::connect(&engine, &QQmlEngine::warnings, &engine, [this](const QList<QQmlError>& errs) {
            for (const QQmlError& e : errs) {
                warnings.append(e.toString());
            }
        });

        engine.rootContext()->setContextProperty(QStringLiteral("hostController"), controller);
        engine.rootContext()->setContextProperty(QStringLiteral("hostApp"), app);
        engine.rootContext()->setContextProperty(QStringLiteral("hostScheme"), scheme);
        engine.rootContext()->setContextProperty(QStringLiteral("hostWidth"), width);
        engine.rootContext()->setContextProperty(QStringLiteral("hostHeight"), height);

        const QString marginLine =
            wrapWithPageMargin ? QStringLiteral("anchors.margins: Metrics.pageMargin") : QString();
        const QString qml = QStringLiteral(R"(
            import QtQuick
            import Phosphor.Design
            import org.phosphor.compositor.controlmodule

            Window {
                id: win
                property bool _themeReady: false
                width: hostWidth
                height: hostHeight
                visible: true
                color: Theme.surface

                Component.onCompleted: {
                    Motion.reduced = true;
                    Theme.followDesktop = false;
                    Theme.scheme = hostScheme;
                    win._themeReady = true;
                }

                Loader {
                    id: pageLoader
                    anchors.fill: parent
                    %2
                    active: win._themeReady
                    sourceComponent: %1 {
                        objectName: "hostedWave2Page"
                        controller: hostController
                        settingsApp: hostApp
                    }
                }
            }
        )")
                                .arg(qmlTypeName, marginLine);

        QQmlComponent component(&engine);
        component.setData(qml.toUtf8(), QUrl(QStringLiteral("inline-wave2-%1.qml").arg(qmlTypeName)));
        QVERIFY2(!component.isError(), qPrintable(component.errorString()));

        windowObj.reset(component.create());
        QVERIFY2(windowObj, qPrintable(component.errorString()));
        window = qobject_cast<QQuickWindow*>(windowObj.get());
        QVERIFY(window != nullptr);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window, 3000));
        QCoreApplication::processEvents();

        page = findQuickItemByObjectName(window, QStringLiteral("hostedWave2Page"));
        QVERIFY(page != nullptr);
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join(QLatin1Char('\n'))));
    }

    void verifySymmetricCentering(const QString& contentColumnObjectName) const
    {
        QCOMPARE(page->property("pageMargin").toReal(), 0.0);
        auto* const contentColumn = findQuickItemByObjectName(window, contentColumnObjectName);
        QVERIFY2(contentColumn != nullptr, qPrintable(contentColumnObjectName));
        const qreal leftMargin = contentColumn->x();
        const qreal rightMargin = page->width() - (contentColumn->x() + contentColumn->width());
        QVERIFY2(std::abs(leftMargin - rightMargin) <= 1.0,
                 qPrintable(QStringLiteral("Asymmetric margins on %1: left=%2 right=%3")
                                .arg(contentColumnObjectName)
                                .arg(leftMargin)
                                .arg(rightMargin)));
    }

    void verifyAnchors(const QStringList& anchors) const
    {
        const QVariantMap registered = page->property("_searchAnchors").toMap();
        for (const QString& anchor : anchors) {
            QVERIFY2(registered.contains(anchor), qPrintable(QStringLiteral("Missing search anchor: %1").arg(anchor)));
            QVERIFY2(registered.value(anchor).value<QObject*>() != nullptr,
                     qPrintable(QStringLiteral("Null search anchor target: %1").arg(anchor)));
            QVERIFY(QMetaObject::invokeMethod(page, "revealAnchor", Q_ARG(QVariant, anchor)));
            QCOMPARE(page->property("_pendingRevealAnchor").toString(), QString());
        }
    }

    void saveCleanScreenshot(const QString& path) const
    {
        if (QQuickItem* focused = window->activeFocusItem()) {
            focused->setFocus(false);
        }
        QCoreApplication::processEvents();
        const QImage shot = window->grabWindow();
        QVERIFY2(!shot.isNull(), qPrintable(path));
        QVERIFY2(shot.save(path), qPrintable(path));
    }
};

PhosphorControl::ModuleMetadata loadModuleMetadata()
{
    QFile file(QStringLiteral(PHOSPHOR_MODULE_METADATA_PATH));
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        return {};
    }
    QStringList errors;
    QStringList warnings;
    return PhosphorControl::ModuleMetadata::parse(doc.object(), QLocale::c(), &errors, &warnings);
}

void armStrictQmlWarnings()
{
    QTest::failOnWarning(QRegularExpression(QStringLiteral("\\.qml:\\d+")));
    QTest::failOnWarning(QRegularExpression(QStringLiteral("Binding loop")));
    QTest::failOnWarning(QRegularExpression(QStringLiteral("coerced to void")));
}

} // namespace

class TestPhase14ControlModuleWave2Pages final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    /// The sidebar draws the symbols of Phosphor.Design only. A name that it does not know leaves an
    /// empty space in front of the page.
    void moduleMetadata_iconsAreInPhosphorDesign()
    {
        QQmlEngine engine;
        QObject* icons = engine.singletonInstance<QObject*>("Phosphor.Design", "Icons");
        QVERIFY(icons != nullptr);
        QFile file(QStringLiteral(PHOSPHOR_MODULE_METADATA_PATH));
        QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(file.errorString()));
        const QJsonObject metadata = QJsonDocument::fromJson(file.readAll()).object();
        QJsonArray entries = metadata.value(QLatin1String("Pages")).toArray();
        QVERIFY(!entries.isEmpty());
        entries.append(metadata);
        for (const QString& list : {QStringLiteral("Categories"), QStringLiteral("Extensions")}) {
            const QJsonArray optional = metadata.value(list).toArray();
            for (const QJsonValue& entry : optional) {
                if (entry.toObject().contains(QLatin1String("Icon"))) {
                    entries.append(entry);
                }
            }
        }
        QStringList unknown;
        for (const QJsonValue& entry : std::as_const(entries)) {
            const QString icon = entry.toObject().value(QLatin1String("Icon")).toString();
            bool isKnown = false;
            QVERIFY(QMetaObject::invokeMethod(icons, "has", Q_RETURN_ARG(bool, isKnown), Q_ARG(QString, icon)));
            if (!isKnown) {
                unknown.append(entry.toObject().value(QLatin1String("Id")).toString() + QLatin1String(": ") + icon);
            }
        }
        QCOMPARE(unknown, QStringList());
    }

    void initTestCase()
    {
        QQuickStyle::setStyle(QStringLiteral("Phosphor.Style"));
    }

    void wave2QmlSourcesPassPurityChecks()
    {
        const QStringList files{
            QStringLiteral("WorkspacesPage.qml"), QStringLiteral("PrivacyPage.qml"),
            QStringLiteral("SessionPage.qml"),    QStringLiteral("IdleLockTab.qml"),
            QStringLiteral("StartupTab.qml"),     QStringLiteral("EnvironmentTab.qml"),
            QStringLiteral("RowPlaces.qml"),      QStringLiteral("PageRow.qml"),
            QStringLiteral("SliderRow.qml"),      QStringLiteral("GesturesPage.qml"),
            QStringLiteral("EffectsPage.qml"),    QStringLiteral("DecorationsPage.qml"),
        };

        const QRegularExpression unannotatedTypedFn(QStringLiteral(
            "function\\s+[A-Za-z_][A-Za-z0-9_]*\\s*\\([^)]*:\\s*[A-Za-z_][A-Za-z0-9_<>]*[^)]*\\)\\s*\\{"));
        const QRegularExpression hardcodedHexColor(QStringLiteral("#[0-9a-fA-F]{3,8}\\b"));

        for (const QString& name : files) {
            const QString path = QStringLiteral(PHOSPHOR_MODULE_QML_DIR "/") + name;
            QFile f(path);
            QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(path));
            const QString src = QString::fromUtf8(f.readAll());

            QVERIFY2(src.contains(QLatin1String("SPDX-License-Identifier: GPL-3.0-or-later")), qPrintable(name));
            QVERIFY2(src.contains(QLatin1String("pragma ComponentBehavior: Bound")), qPrintable(name));
            QVERIFY2(!src.contains(QLatin1String("Kirigami")), qPrintable(name));
            QVERIFY2(!src.contains(QLatin1String("org.kde.kirigami")), qPrintable(name));
            QVERIFY2(!src.contains(QLatin1String("QtQuick.Controls")), qPrintable(name));
            QVERIFY2(!src.contains(QLatin1String("PhosphorMotionAnimation")), qPrintable(name));
            QVERIFY2(!src.contains(QLatin1String("%n")), qPrintable(name));

            const QRegularExpressionMatch fnMatch = unannotatedTypedFn.match(src);
            QVERIFY2(!fnMatch.hasMatch(),
                     qPrintable(QStringLiteral("%1 has typed-parameter function without return type: %2")
                                    .arg(name, fnMatch.captured(0))));

            const QRegularExpressionMatch colorMatch = hardcodedHexColor.match(src);
            QVERIFY2(!colorMatch.hasMatch(),
                     qPrintable(QStringLiteral("%1 has hardcoded hex color: %2").arg(name, colorMatch.captured(0))));
        }
    }

    void workspacesPageAnchorsControlsAndDiscard()
    {
        armStrictQmlWarnings();

        const PhosphorControl::ModuleMetadata meta = loadModuleMetadata();
        const PhosphorControl::ModulePageMetadata* const pageMeta = meta.page(QStringLiteral("workspaces"));
        QVERIFY(pageMeta != nullptr);
        QVERIFY(!pageMeta->anchors.isEmpty());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        WorkspacesPageController ctrl(QStringLiteral("phosphor:workspaces"), &store);
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("WorkspacesPage"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifySymmetricCentering(QStringLiteral("workspacesContentColumn"));
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyAnchors(pageMeta->anchors);
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* const dynamicSwitch = findQuickItemByObjectName(host.window, QStringLiteral("workspacesDynamicSwitch"));
        auto* const countRow = findQuickItemByObjectName(host.window, QStringLiteral("workspacesCountRow"));
        auto* const countSpin = findQuickItemByObjectName(host.window, QStringLiteral("workspacesCountSpin"));
        auto* const perScreenSwitch =
            findQuickItemByObjectName(host.window, QStringLiteral("workspacesPerScreenSwitch"));
        auto* const wrapSegmented = findQuickItemByObjectName(host.window, QStringLiteral("workspacesWrapSegmented"));
        auto* const newNameField = findQuickItemByObjectName(host.window, QStringLiteral("workspacesNewNameField"));
        auto* const newNameError = findQuickItemByObjectName(host.window, QStringLiteral("workspacesNewNameError"));
        auto* const addButton = findQuickItemByObjectName(host.window, QStringLiteral("workspacesAddButton"));
        QVERIFY(dynamicSwitch && countRow && countSpin && perScreenSwitch && wrapSegmented && newNameField
                && newNameError && addButton);

        QCOMPARE(dynamicSwitch->property("checked").toBool(), true);
        QCOMPARE(countRow->isVisible(), false);

        // Toggle dynamic off -> count row becomes visible and SpinBox binds cleanly.
        QVERIFY(QMetaObject::invokeMethod(dynamicSwitch, "toggle"));
        QVERIFY(QMetaObject::invokeMethod(dynamicSwitch, "toggled"));
        QCOMPARE(ctrl.dynamic(), false);
        QCOMPARE(countRow->isVisible(), true);
        host.verifyAnchors(QStringList{QStringLiteral("workspaceCount")});
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* const countEditor = qobject_cast<QQuickItem*>(countSpin->property("contentItem").value<QObject*>());
        QVERIFY(countEditor != nullptr);
        countSpin->forceActiveFocus();
        QTRY_VERIFY(countSpin->hasActiveFocus());

        countSpin->setProperty("value", 7);
        QVERIFY(QMetaObject::invokeMethod(countSpin, "valueModified"));
        QCOMPARE(ctrl.count(), 7);
        countEditor->setProperty("text", QStringLiteral("29"));

        // Discard while focused reverts value and uncommitted text; stepping stays reactive.
        ctrl.discard();
        QCOMPARE(ctrl.dynamic(), true);
        QCOMPARE(ctrl.count(), 4);
        QCOMPARE(countSpin->property("value").toInt(), 4);
        QCOMPARE(countEditor->property("text").toString(), countSpin->property("displayText").toString());

        QVERIFY(QMetaObject::invokeMethod(countSpin, "increase"));
        QCOMPARE(countSpin->property("value").toInt(), 5);
        QCOMPARE(countEditor->property("text").toString(), countSpin->property("displayText").toString());
        ctrl.discard();

        // Segmented + per-screen switch + named workspaces list CRUD and duplicate rejection.
        QVERIFY(QMetaObject::invokeMethod(perScreenSwitch, "toggle"));
        QVERIFY(QMetaObject::invokeMethod(perScreenSwitch, "toggled"));
        QCOMPARE(ctrl.perOutput(), true);

        QVERIFY(QMetaObject::invokeMethod(wrapSegmented, "picked", Q_ARG(QVariant, true)));
        QCOMPARE(ctrl.wrap(), true);
        QCOMPARE(wrapSegmented->property("value").toBool(), true);

        newNameField->setProperty("text", QStringLiteral("Code"));
        QVERIFY(QMetaObject::invokeMethod(addButton, "clicked"));
        newNameField->setProperty("text", QStringLiteral("Web"));
        QVERIFY(QMetaObject::invokeMethod(addButton, "clicked"));
        QCOMPARE(ctrl.names(), (QStringList{QStringLiteral("Code"), QStringLiteral("Web")}));

        // Duplicate name shows the inline error below the add field and above row 0 without a floating popup.
        newNameField->setProperty("text", QStringLiteral("Code"));
        QVERIFY(QMetaObject::invokeMethod(addButton, "clicked"));
        QCOMPARE(newNameField->property("errorText").toString(), QString());
        QCOMPARE(newNameError->isVisible(), true);
        QCOMPARE(newNameError->property("text").toString(), QStringLiteral("Enter a unique workspace name."));

        auto* const row0 = findQuickItemByObjectName(host.window, QStringLiteral("workspacesNameRow:0"));
        QVERIFY(row0 != nullptr);
        auto polishPostOrder = [](auto& self, QQuickItem* item) -> void {
            if (!item) {
                return;
            }
            for (QQuickItem* child : item->childItems()) {
                self(self, child);
            }
            item->ensurePolished();
        };
        polishPostOrder(polishPostOrder, host.window->contentItem());
        QCoreApplication::processEvents();
        polishPostOrder(polishPostOrder, host.window->contentItem());
        QTRY_VERIFY(newNameError->width() > 0.0 && newNameError->height() > 0.0 && row0->height() > 0.0);
        const QRectF fieldScene =
            newNameField->mapRectToScene(QRectF(0.0, 0.0, newNameField->width(), newNameField->height()));
        const QRectF errorScene =
            newNameError->mapRectToScene(QRectF(0.0, 0.0, newNameError->width(), newNameError->height()));
        const QRectF row0Scene = row0->mapRectToScene(QRectF(0.0, 0.0, row0->width(), row0->height()));
        QVERIFY2(fieldScene.bottom() <= errorScene.top(),
                 qPrintable(QStringLiteral("Add field (%1..%2) overlapped inline error (%3..%4)")
                                .arg(fieldScene.top())
                                .arg(fieldScene.bottom())
                                .arg(errorScene.top())
                                .arg(errorScene.bottom())));
        QVERIFY2(errorScene.bottom() <= row0Scene.top(),
                 qPrintable(QStringLiteral("Inline error (%1..%2) overlapped row 0 (%3..%4)")
                                .arg(errorScene.top())
                                .arg(errorScene.bottom())
                                .arg(row0Scene.top())
                                .arg(row0Scene.bottom())));

        // Editing the field clears the inline error and Accessible.description.
        QVERIFY(QMetaObject::invokeMethod(newNameField, "textEdited"));
        QCOMPARE(newNameError->isVisible(), false);
        QCOMPARE(newNameError->property("text").toString(), QString());

        // Re-trigger duplicate error and verify dismissing it clears the error.
        newNameField->setProperty("text", QStringLiteral("Code"));
        QVERIFY(QMetaObject::invokeMethod(addButton, "clicked"));
        QCOMPARE(newNameError->isVisible(), true);
        QVERIFY(QMetaObject::invokeMethod(newNameError, "dismissed"));
        QCOMPARE(newNameError->isVisible(), false);
        QCOMPARE(newNameError->property("text").toString(), QString());

        // Re-trigger duplicate error and confirm Applying clears it when applyResult(true, "") fires.
        newNameField->setProperty("text", QStringLiteral("Code"));
        QVERIFY(QMetaObject::invokeMethod(addButton, "clicked"));
        QCOMPARE(newNameError->isVisible(), true);
        QSignalSpy applySpy(&ctrl, &PhosphorControl::PageController::applyResult);
        ctrl.apply();
        QCOMPARE(applySpy.count(), 1);
        QCOMPARE(applySpy.first().at(0).toBool(), true);
        QCOMPARE(newNameError->isVisible(), false);
        QCOMPARE(newNameError->property("text").toString(), QString());

        // Re-trigger duplicate error and confirm discard also clears it cleanly.
        newNameField->setProperty("text", QStringLiteral("Code"));
        QVERIFY(QMetaObject::invokeMethod(addButton, "clicked"));
        QCOMPARE(newNameError->isVisible(), true);

        auto* const moveDown0 = findQuickItemByObjectName(host.window, QStringLiteral("workspacesMoveDownButton:0"));
        QVERIFY(moveDown0 != nullptr);
        QVERIFY(QMetaObject::invokeMethod(moveDown0, "clicked"));
        QCOMPARE(ctrl.names(), (QStringList{QStringLiteral("Web"), QStringLiteral("Code")}));
        QCOMPARE(newNameError->isVisible(), true);

        ctrl.discard();
        QCOMPARE(ctrl.names(), (QStringList{QStringLiteral("Code"), QStringLiteral("Web")}));
        QCOMPARE(newNameError->isVisible(), false);
        QCOMPARE(newNameError->property("text").toString(), QString());
        QCOMPARE(wrapSegmented->property("value").toBool(), true);
        QVERIFY2(host.warnings.isEmpty(), qPrintable(host.warnings.join(QLatin1Char('\n'))));
    }

    void sessionPageStartupTab()
    {
        armStrictQmlWarnings();

        const PhosphorControl::ModuleMetadata meta = loadModuleMetadata();
        const PhosphorControl::ModulePageMetadata* const pageMeta = meta.page(QStringLiteral("session"));
        QVERIFY(pageMeta != nullptr);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        SessionPageController ctrl(QStringLiteral("phosphor:session"), &store, nullptr);
        StartupDomain& startup = *ctrl.startup();
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("SessionPage"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifySymmetricCentering(QStringLiteral("sessionContentColumn"));
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyAnchors(pageMeta->anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto item = [&host](const QString& name) {
            return findQuickItemByObjectName(host.window, name);
        };
        QQuickItem* const tabs = item(QStringLiteral("sessionTabSlot"));
        QVERIFY(tabs);
        QVERIFY(
            QMetaObject::invokeMethod(host.page, "revealAnchor", Q_ARG(QVariant, QStringLiteral("startupCommands"))));
        QCOMPARE(tabs->property("currentTabId").toString(), QStringLiteral("startup"));

        QQuickItem* const autostart = item(QStringLiteral("xdgAutostartControl"));
        QVERIFY(autostart);
        QVERIFY(QMetaObject::invokeMethod(autostart, "toggle"));
        QVERIFY(QMetaObject::invokeMethod(autostart, "toggled"));
        QCOMPARE(startup.xdgAutostart(), false);
        QCOMPARE(item(QStringLiteral("xdgAutostartRow"))->property("modified").toBool(), true);

        // With no command there is only the button of the empty state. It opens the field.
        QQuickItem* const empty = item(QStringLiteral("startupNoCommands"));
        QQuickItem* const first = item(QStringLiteral("startupAddFirstCommand"));
        QQuickItem* const field = item(QStringLiteral("startupCommandField"));
        QQuickItem* const add = item(QStringLiteral("startupCommandAdd"));
        QVERIFY(empty && first && field && add);
        QVERIFY(empty->isVisible());
        QVERIFY(!add->isVisible());
        QVERIFY(QMetaObject::invokeMethod(first, "clicked"));
        QVERIFY(!empty->isVisible());
        QVERIFY(field->isVisible());
        QTRY_VERIFY(field->hasActiveFocus());
        // Escape goes back to the empty state and its button.
        QTest::keyClick(host.window, Qt::Key_Escape);
        QVERIFY(empty->isVisible());
        QTRY_VERIFY(first->hasActiveFocus());

        const auto type = [&](const QByteArray& text) {
            for (const char character : text) {
                QTest::keyClick(host.window, character);
            }
            QTest::keyClick(host.window, Qt::Key_Return);
        };
        QVERIFY(QMetaObject::invokeMethod(first, "clicked"));
        QTRY_VERIFY(field->hasActiveFocus());
        // Text with no program stays with its reason.
        type("\"\"");
        QCOMPARE(startup.commandCount(), 0);
        QCOMPARE(field->property("errorText").toString(), QStringLiteral("Enter a command"));
        QVERIFY(field->isVisible());
        QTest::keyClick(host.window, Qt::Key_Backspace);
        QTest::keyClick(host.window, Qt::Key_Backspace);
        QCOMPARE(field->property("errorText").toString(), QString());
        type("lambent --panel");
        QCOMPARE(startup.execOnce(), QStringList{QStringLiteral("lambent --panel")});
        QVERIFY(!field->isVisible());
        QTRY_VERIFY(add->hasActiveFocus());
        for (const char* const command : {"kanshictl reload", "mako"}) {
            QVERIFY(QMetaObject::invokeMethod(add, "clicked"));
            QTRY_VERIFY(field->hasActiveFocus());
            type(command);
        }
        QCOMPARE(startup.commandCount(), 3);

        // The list of a row moves its command, and the row and its control stay.
        QQuickItem* const runs = item(QStringLiteral("startupCommandRuns1"));
        QVERIFY(runs);
        QCOMPARE(runs->property("displayText").toString(), QStringLiteral("Once"));
        runs->forceActiveFocus();
        QVERIFY(QMetaObject::invokeMethod(runs, "activated", Q_ARG(int, 1)));
        QCOMPARE(startup.execOnReload(), QStringList{QStringLiteral("kanshictl reload")});
        QCOMPARE(item(QStringLiteral("startupCommandRuns1")), runs);
        QVERIFY(runs->hasActiveFocus());
        QCOMPARE(runs->property("displayText").toString(), QStringLiteral("On every reload"));
        // The list still follows the setting after a selection with the keys.
        QTest::keyClick(host.window, Qt::Key_Up);
        QTRY_VERIFY(startup.execOnReload().isEmpty());
        QVERIFY(startup.setEveryReload(1, true));
        QCOMPARE(runs->property("currentIndex").toInt(), 1);
        QCOMPARE(item(QStringLiteral("startupCommand1"))->property("text").toString(),
                 QStringLiteral("kanshictl reload"));

        // The keys stay on the buttons of the rows, and go to "Add" after the last row.
        QQuickItem* const remove = item(QStringLiteral("startupCommandRemove1"));
        QVERIFY(remove);
        remove->forceActiveFocus();
        QVERIFY(QMetaObject::invokeMethod(remove, "clicked"));
        QCOMPARE(startup.execOnce(), (QStringList{QStringLiteral("lambent --panel"), QStringLiteral("mako")}));
        QVERIFY(remove->hasActiveFocus());
        QCOMPARE(item(QStringLiteral("startupCommand1"))->property("text").toString(), QStringLiteral("mako"));
        QVERIFY(QMetaObject::invokeMethod(remove, "clicked"));
        QTRY_VERIFY(add->hasActiveFocus());
        QQuickItem* const last = item(QStringLiteral("startupCommandRemove0"));
        QVERIFY(last);
        last->forceActiveFocus();
        QVERIFY(QMetaObject::invokeMethod(last, "clicked"));
        QVERIFY(empty->isVisible());
        QTRY_VERIFY(first->hasActiveFocus());

        startup.discard();
        QCOMPARE(autostart->property("checked").toBool(), true);
        QVERIFY2(host.warnings.isEmpty(), qPrintable(host.warnings.join(QLatin1Char('\n'))));
    }

    void sessionPageEnvironmentTab()
    {
        armStrictQmlWarnings();

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        SessionPageController ctrl(QStringLiteral("phosphor:session"), &store, nullptr);
        StartupDomain& startup = *ctrl.startup();
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.load(QStringLiteral("SessionPage"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        const auto item = [&host](const QString& name) {
            return findQuickItemByObjectName(host.window, name);
        };
        QVERIFY(QMetaObject::invokeMethod(host.page, "revealAnchor",
                                          Q_ARG(QVariant, QStringLiteral("sessionEnvironment"))));
        QCOMPARE(item(QStringLiteral("sessionTabSlot"))->property("currentTabId").toString(),
                 QStringLiteral("environment"));
        QQuickItem* const name = item(QStringLiteral("pairName"));
        QQuickItem* const value = item(QStringLiteral("pairValue"));
        QQuickItem* const add = item(QStringLiteral("pairAdd"));
        QVERIFY(name && value && add);

        // A name that the session cannot have shows its reason.
        QVERIFY(QMetaObject::invokeMethod(add, "clicked"));
        value->setProperty("text", QStringLiteral("1.25"));
        for (const QString& wrong : {QStringLiteral("123BAD"), QStringLiteral("WAYLAND_DISPLAY")}) {
            name->setProperty("text", wrong);
            QVERIFY(QMetaObject::invokeMethod(add, "clicked"));
            QVERIFY(!name->property("errorText").toString().isEmpty());
            QVERIFY(startup.environment().isEmpty());
        }
        name->setProperty("text", QStringLiteral("QT_SCALE_FACTOR"));
        QVERIFY(QMetaObject::invokeMethod(add, "clicked"));
        QCOMPARE(startup.environment(), (QVariantMap{{QStringLiteral("QT_SCALE_FACTOR"), QStringLiteral("1.25")}}));
        QCOMPARE(item(QStringLiteral("pair_QT_SCALE_FACTOR"))->property("text").toString(),
                 QStringLiteral("QT_SCALE_FACTOR = 1.25"));

        QVERIFY(QMetaObject::invokeMethod(item(QStringLiteral("pairRemove_QT_SCALE_FACTOR")), "clicked"));
        QVERIFY(startup.environment().isEmpty());
        QVERIFY(!startup.isDirty());
        QVERIFY2(host.warnings.isEmpty(), qPrintable(host.warnings.join(QLatin1Char('\n'))));
    }

    void privacyPageList()
    {
        armStrictQmlWarnings();

        const PhosphorControl::ModuleMetadata meta = loadModuleMetadata();
        const PhosphorControl::ModulePageMetadata* const pageMeta = meta.page(QStringLiteral("privacy"));
        QVERIFY(pageMeta != nullptr);
        QVERIFY(!pageMeta->anchors.isEmpty());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        PrivacyPageController ctrl(QStringLiteral("phosphor:privacy"), &store);
        PhosphorControl::ApplicationController app;
        PageHost host;
        host.load(QStringLiteral("PrivacyPage"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifySymmetricCentering(QStringLiteral("privacyContentColumn"));
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyAnchors(pageMeta->anchors);
        if (QTest::currentTestFailed()) {
            return;
        }
        auto* const field = findQuickItemByObjectName(host.window, QStringLiteral("privacyBlockAppField"));
        auto* const block = findQuickItemByObjectName(host.window, QStringLiteral("privacyBlockAppButton"));
        QVERIFY(field && block);
        field->setProperty("text", QStringLiteral("org.keepassxc.KeePassXC"));
        QVERIFY(QMetaObject::invokeMethod(block, "clicked"));
        QCOMPARE(ctrl.screencastBlockAppIds(), QStringList{QStringLiteral("org.keepassxc.KeePassXC")});
        QCOMPARE(field->property("text").toString(), QString());
        QQuickItem* const remove =
            findQuickItemByObjectName(host.window, QStringLiteral("privacyRemoveBlockedAppButton:0"));
        QVERIFY(remove);
        QVERIFY(QMetaObject::invokeMethod(remove, "clicked"));
        QVERIFY(ctrl.screencastBlockAppIds().isEmpty());
        QVERIFY(!ctrl.isDirty());

        // The keys stay on the button at the place of the removed app, and go to the field after the last one.
        for (const QString& appId : {QStringLiteral("org.example.One"), QStringLiteral("org.example.Two")}) {
            QVERIFY(ctrl.addBlockedAppId(appId));
        }
        QQuickItem* const first =
            findQuickItemByObjectName(host.window, QStringLiteral("privacyRemoveBlockedAppButton:0"));
        QVERIFY(first);
        first->forceActiveFocus();
        QVERIFY(QMetaObject::invokeMethod(first, "clicked"));
        QVERIFY(first->hasActiveFocus());
        QCOMPARE(findQuickItemByObjectName(host.window, QStringLiteral("privacyBlockedAppRow:0"))
                     ->property("text")
                     .toString(),
                 QStringLiteral("org.example.Two"));
        QVERIFY(QMetaObject::invokeMethod(first, "clicked"));
        QTRY_VERIFY(field->hasActiveFocus());
        QVERIFY2(host.warnings.isEmpty(), qPrintable(host.warnings.join(QLatin1Char('\n'))));
    }

    void gesturesPageAnchorsCombosBindingsAndAdvanced()
    {
        armStrictQmlWarnings();

        const PhosphorControl::ModuleMetadata meta = loadModuleMetadata();
        const PhosphorControl::ModulePageMetadata* const pageMeta = meta.page(QStringLiteral("gestures"));
        QVERIFY(pageMeta != nullptr);
        QVERIFY(!pageMeta->anchors.isEmpty());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        GesturesPageController ctrl(QStringLiteral("phosphor:gestures"), &store);
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("GesturesPage"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifySymmetricCentering(QStringLiteral("gesturesContentColumn"));
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyAnchors(pageMeta->anchors);
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* const swipe3HCombo =
            findQuickItemByObjectName(host.window, QStringLiteral("gesturesSwipe3HorizontalCombo"));
        auto* const swipeDistanceSlider =
            findQuickItemByObjectName(host.window, QStringLiteral("gesturesSwipeDistanceSlider"));
        auto* const wayCombo = findQuickItemByObjectName(host.window, QStringLiteral("gesturesWayCombo"));
        auto* const fingersSpin = findQuickItemByObjectName(host.window, QStringLiteral("gesturesFingersSpin"));
        auto* const addBindingBtn = findQuickItemByObjectName(host.window, QStringLiteral("gesturesAddBindingButton"));
        auto* const dndDelayRow = findQuickItemByObjectName(host.window, QStringLiteral("gesturesDndEdgeDelayRow"));
        auto* const barrierRow = findQuickItemByObjectName(host.window, QStringLiteral("gesturesHotCornerBarrierRow"));
        auto* const topLeftCombo = findQuickItemByObjectName(host.window, QStringLiteral("gesturesTopLeftCombo"));
        QVERIFY(swipe3HCombo && swipeDistanceSlider && wayCombo && fingersSpin && addBindingBtn && dndDelayRow
                && barrierRow && topLeftCombo);

        // Combo popup right-alignment bindings when popup is wider than button.
        QObject* const popupObj = swipe3HCombo->property("popup").value<QObject*>();
        QVERIFY(popupObj != nullptr);
        QCOMPARE(popupObj->property("leftMargin").toReal(), 8.0);
        QCOMPARE(popupObj->property("rightMargin").toReal(), 8.0);
        QVERIFY(QMetaObject::invokeMethod(popupObj, "open"));
        QTRY_COMPARE(popupObj->property("visible").toBool(), true);
        const qreal popupW = popupObj->property("width").toReal();
        const qreal popupX = popupObj->property("x").toReal();
        const qreal expectedPopupX = swipe3HCombo->width() - popupW;
        QVERIFY2(std::abs(popupX - expectedPopupX) <= 0.5,
                 qPrintable(QStringLiteral("comboW=%1 popupW=%2 popupX=%3 expectedX=%4")
                                .arg(swipe3HCombo->width())
                                .arg(popupW)
                                .arg(popupX)
                                .arg(expectedPopupX)));
        QVERIFY(QMetaObject::invokeMethod(popupObj, "close"));
        QTRY_COMPARE(popupObj->property("visible").toBool(), false);

        // Changing swipe combo updates controller; discard reverts currentIndex.
        swipe3HCombo->setProperty("currentIndex", 1); // workspace-switch
        QVERIFY(QMetaObject::invokeMethod(swipe3HCombo, "activated", Q_ARG(int, 1)));
        QCOMPARE(ctrl.swipe3Horizontal(), QStringLiteral("workspace-switch"));

        // Slider moved updates controller.
        swipeDistanceSlider->setProperty("value", 200.0);
        QVERIFY(QMetaObject::invokeMethod(swipeDistanceSlider, "moved"));
        QCOMPARE(ctrl.swipeDistancePx(), 200);

        // Switching gestureWay from pinch to swipe updates fingersSpin.from from 2 to 3.
        QCOMPARE(fingersSpin->property("from").toInt(), 2);
        fingersSpin->setProperty("value", 2);
        wayCombo->setProperty("currentIndex", 2); // swipe:left
        QCOMPARE(fingersSpin->property("from").toInt(), 3);
        QCOMPARE(fingersSpin->property("value").toInt(), 3);

        // Add & remove custom gesture binding.
        QVERIFY(QMetaObject::invokeMethod(addBindingBtn, "clicked"));
        QCOMPARE(ctrl.bindings().size(), 1);
        QQuickItem* removeBtn0 = nullptr;
        QTRY_VERIFY(
            (removeBtn0 = findQuickItemByObjectName(host.window, QStringLiteral("gesturesRemoveBindingButton:0")))
            != nullptr);
        QVERIFY(QMetaObject::invokeMethod(removeBtn0, "clicked"));
        QVERIFY(ctrl.bindings().isEmpty());

        // Advanced-only rows follow showAdvanced (defaults to true in PageRegistry).
        QCOMPARE(dndDelayRow->isVisible(), true);
        QCOMPARE(barrierRow->isVisible(), true);
        app.registry()->setShowAdvanced(false);
        QCOMPARE(dndDelayRow->isVisible(), false);
        QCOMPARE(barrierRow->isVisible(), false);
        app.registry()->setShowAdvanced(true);
        QCOMPARE(dndDelayRow->isVisible(), true);
        QCOMPARE(barrierRow->isVisible(), true);

        // Hot corner combo + discard.
        topLeftCombo->setProperty("currentIndex", 1); // overview
        QVERIFY(QMetaObject::invokeMethod(topLeftCombo, "activated", Q_ARG(int, 1)));
        QCOMPARE(ctrl.topLeft(), QStringLiteral("overview"));

        ctrl.discard();
        QCOMPARE(ctrl.swipe3Horizontal(), QStringLiteral("scrolling-pan"));
        QCOMPARE(swipe3HCombo->property("currentValue").toString(), QStringLiteral("scrolling-pan"));
        QCOMPARE(ctrl.swipeDistancePx(), 120);
        QCOMPARE(ctrl.topLeft(), QStringLiteral("none"));
        QCOMPARE(topLeftCombo->property("currentValue").toString(), QStringLiteral("none"));
        QVERIFY2(host.warnings.isEmpty(), qPrintable(host.warnings.join(QLatin1Char('\n'))));
    }

    void effectsPageAnchorsSpinBoxesSlidersAndDiscard()
    {
        armStrictQmlWarnings();

        const PhosphorControl::ModuleMetadata meta = loadModuleMetadata();
        const PhosphorControl::ModulePageMetadata* const pageMeta = meta.page(QStringLiteral("effects"));
        QVERIFY(pageMeta != nullptr);
        QVERIFY(!pageMeta->anchors.isEmpty());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        EffectsPageController ctrl(QStringLiteral("phosphor:effects"), &store, nullptr);
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("EffectsPage"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifySymmetricCentering(QStringLiteral("effectsContentColumn"));
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyAnchors(pageMeta->anchors);
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* const blurSwitch = findQuickItemByObjectName(host.window, QStringLiteral("effectsBlurEnabledSwitch"));
        auto* const blurRadiusRow = findQuickItemByObjectName(host.window, QStringLiteral("effectsBlurRadiusRow"));
        auto* const blurRadiusSpin = findQuickItemByObjectName(host.window, QStringLiteral("effectsBlurRadiusSpin"));
        auto* const blurStrengthSlider =
            findQuickItemByObjectName(host.window, QStringLiteral("effectsBlurStrengthSlider"));
        auto* const wobblySwitch = findQuickItemByObjectName(host.window, QStringLiteral("effectsWobblyEnabledSwitch"));
        auto* const wobblyStiffnessRow =
            findQuickItemByObjectName(host.window, QStringLiteral("effectsWobblyStiffnessRow"));
        auto* const layoutSpin = findQuickItemByObjectName(host.window, QStringLiteral("effectsLayoutTransitionSpin"));
        QVERIFY(blurSwitch && blurRadiusRow && blurRadiusSpin && blurStrengthSlider && wobblySwitch
                && wobblyStiffnessRow && layoutSpin);

        QCOMPARE(blurRadiusRow->isEnabled(), true);
        QCOMPARE(wobblyStiffnessRow->isEnabled(), false);

        // Toggle wobbly on -> stiffness row enables.
        QVERIFY(QMetaObject::invokeMethod(wobblySwitch, "toggle"));
        QVERIFY(QMetaObject::invokeMethod(wobblySwitch, "toggled"));
        QCOMPARE(ctrl.wobblyEnabled(), true);
        QCOMPARE(wobblyStiffnessRow->isEnabled(), true);

        // Focused SpinBox edit + uncommitted text + discard + reactivity check.
        auto* const layoutEditor = qobject_cast<QQuickItem*>(layoutSpin->property("contentItem").value<QObject*>());
        QVERIFY(layoutEditor != nullptr);
        layoutSpin->forceActiveFocus();
        QTRY_VERIFY(layoutSpin->hasActiveFocus());

        layoutSpin->setProperty("value", 360);
        QVERIFY(QMetaObject::invokeMethod(layoutSpin, "valueModified"));
        QCOMPARE(ctrl.layoutTransitionMs(), 360);
        layoutEditor->setProperty("text", QStringLiteral("999"));

        ctrl.discard();
        QCOMPARE(ctrl.layoutTransitionMs(), 200);
        QCOMPARE(layoutSpin->property("value").toInt(), 200);
        QCOMPARE(layoutEditor->property("text").toString(), layoutSpin->property("displayText").toString());

        QVERIFY(QMetaObject::invokeMethod(layoutSpin, "increase"));
        QCOMPARE(layoutSpin->property("value").toInt(), 220);
        QCOMPARE(layoutEditor->property("text").toString(), layoutSpin->property("displayText").toString());

        // ResetToDefaults while focused reverts cleanly.
        ctrl.setLayoutTransitionMs(420);
        QCOMPARE(layoutSpin->property("value").toInt(), 420);
        ctrl.resetToDefaults();
        QCOMPARE(layoutSpin->property("value").toInt(), 200);
        QCOMPARE(layoutEditor->property("text").toString(), layoutSpin->property("displayText").toString());

        // Slider updates controller and discard reverts.
        blurStrengthSlider->setProperty("value", 75.0);
        QVERIFY(QMetaObject::invokeMethod(blurStrengthSlider, "moved"));
        QVERIFY(std::abs(ctrl.blurStrength() - 0.75) < 0.01);

        QVERIFY(QMetaObject::invokeMethod(blurSwitch, "toggle"));
        QVERIFY(QMetaObject::invokeMethod(blurSwitch, "toggled"));
        QCOMPARE(blurRadiusRow->isEnabled(), false);

        ctrl.discard();
        QCOMPARE(ctrl.blurEnabled(), true);
        QCOMPARE(blurRadiusRow->isEnabled(), true);
        QVERIFY(std::abs(ctrl.blurStrength() - 1.0) < 0.01);
        QVERIFY2(host.warnings.isEmpty(), qPrintable(host.warnings.join(QLatin1Char('\n'))));
    }

    void decorationsPageAnchorsColorsThemesButtonsAndDiscard()
    {
        armStrictQmlWarnings();

        const PhosphorControl::ModuleMetadata meta = loadModuleMetadata();
        const PhosphorControl::ModulePageMetadata* const pageMeta = meta.page(QStringLiteral("decorations"));
        QVERIFY(pageMeta != nullptr);
        QVERIFY(!pageMeta->anchors.isEmpty());

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        DecorationsPageController ctrl(QStringLiteral("phosphor:decorations"), &store);
        PhosphorControl::ApplicationController app;

        PageHost host;
        host.load(QStringLiteral("DecorationsPage"), &ctrl, &app);
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifySymmetricCentering(QStringLiteral("decorationsContentColumn"));
        if (QTest::currentTestFailed()) {
            return;
        }
        host.verifyAnchors(pageMeta->anchors);
        if (QTest::currentTestFailed()) {
            return;
        }

        auto* const modeSeg = findQuickItemByObjectName(host.window, QStringLiteral("decorationsModeSegmented"));
        auto* const titleBarSpin =
            findQuickItemByObjectName(host.window, QStringLiteral("decorationsTitleBarHeightSpin"));
        auto* const themeCombo = findQuickItemByObjectName(host.window, QStringLiteral("decorationsThemeCombo"));
        auto* const refreshBtn =
            findQuickItemByObjectName(host.window, QStringLiteral("decorationsRefreshThemesButton"));
        auto* const addTitlebarBtn =
            findQuickItemByObjectName(host.window, QStringLiteral("decorationsAddTitlebarButton"));
        auto* const activeTitleColorBtn =
            findQuickItemByObjectName(host.window, QStringLiteral("decorationsActiveTitleColorButton"));
        auto* const shadowColorBtn =
            findQuickItemByObjectName(host.window, QStringLiteral("decorationsShadowColorButton"));
        auto* const borderPackField =
            findQuickItemByObjectName(host.window, QStringLiteral("decorationsBorderPackField"));
        auto* const packPathField = findQuickItemByObjectName(host.window, QStringLiteral("decorationsPackPathField"));
        auto* const addPackPathBtn =
            findQuickItemByObjectName(host.window, QStringLiteral("decorationsAddPackPathButton"));
        QVERIFY(modeSeg && titleBarSpin && themeCombo && refreshBtn && addTitlebarBtn && activeTitleColorBtn
                && shadowColorBtn && borderPackField && packPathField && addPackPathBtn);

        // Segmented mode pick + discard.
        QVERIFY(QMetaObject::invokeMethod(modeSeg, "picked", Q_ARG(QVariant, QStringLiteral("auto"))));
        QCOMPARE(ctrl.decorationMode(), QStringLiteral("auto"));
        QCOMPARE(modeSeg->property("value").toString(), QStringLiteral("auto"));

        // Dynamic theme combo keeps index synced across refreshDecorationThemes().
        QVERIFY(QMetaObject::invokeMethod(refreshBtn, "clicked"));
        QCOMPARE(themeCombo->property("currentValue").toString(), ctrl.decorationTheme());
        QObject* const themePopup = themeCombo->property("popup").value<QObject*>();
        QVERIFY(themePopup != nullptr);
        QCOMPARE(themePopup->property("leftMargin").toReal(), 8.0);
        QCOMPARE(themePopup->property("rightMargin").toReal(), 8.0);
        QVERIFY(QMetaObject::invokeMethod(themePopup, "open"));
        QTRY_COMPARE(themePopup->property("visible").toBool(), true);
        const qreal themePopupW = themePopup->property("width").toReal();
        const qreal themePopupX = themePopup->property("x").toReal();
        const qreal expectedThemeX = themeCombo->width() - themePopupW;
        QVERIFY2(std::abs(themePopupX - expectedThemeX) <= 0.5,
                 qPrintable(QStringLiteral("themeComboW=%1 popupW=%2 popupX=%3 expectedX=%4")
                                .arg(themeCombo->width())
                                .arg(themePopupW)
                                .arg(themePopupX)
                                .arg(expectedThemeX)));
        QVERIFY(QMetaObject::invokeMethod(themePopup, "close"));
        QTRY_COMPARE(themePopup->property("visible").toBool(), false);

        // Titlebar buttons add / flip / remove.
        const int initialRightCount = ctrl.rightButtons().size();
        QVERIFY(QMetaObject::invokeMethod(addTitlebarBtn, "clicked"));
        QCOMPARE(ctrl.rightButtons().size(), initialRightCount + 1);
        QQuickItem* flipRight0 = nullptr;
        QTRY_VERIFY((flipRight0 = findQuickItemByObjectName(host.window, QStringLiteral("decorationsChipFlip:right:0")))
                    != nullptr);
        QVERIFY(QMetaObject::invokeMethod(flipRight0, "clicked"));
        QCOMPARE(ctrl.leftButtons().size(), 1);

        // ColorButton binding stays intact after editing and reverts cleanly on discard.
        const QString origActiveColor = ctrl.activeTitleColor();
        activeTitleColorBtn->setProperty("color", QColor(QStringLiteral("#cc112233")));
        QVERIFY(QMetaObject::invokeMethod(activeTitleColorBtn, "edited"));
        QCOMPARE(ctrl.activeTitleColor(), QStringLiteral("#cc112233"));

        shadowColorBtn->setProperty("color", QColor(QStringLiteral("#80010203")));
        QVERIFY(QMetaObject::invokeMethod(shadowColorBtn, "edited"));
        QCOMPARE(ctrl.shadowColor(), QStringLiteral("#80010203"));

        // Focused SpinBox + focused TextField discard.
        auto* const titleBarEditor = qobject_cast<QQuickItem*>(titleBarSpin->property("contentItem").value<QObject*>());
        QVERIFY(titleBarEditor != nullptr);
        titleBarSpin->forceActiveFocus();
        QTRY_VERIFY(titleBarSpin->hasActiveFocus());
        titleBarSpin->setProperty("value", 44);
        QVERIFY(QMetaObject::invokeMethod(titleBarSpin, "valueModified"));
        QCOMPARE(ctrl.titleBarHeight(), 44);
        titleBarEditor->setProperty("text", QStringLiteral("99"));

        ctrl.discard();
        QCOMPARE(ctrl.titleBarHeight(), 36);
        QCOMPARE(titleBarSpin->property("value").toInt(), 36);
        QCOMPARE(titleBarEditor->property("text").toString(), titleBarSpin->property("displayText").toString());
        QCOMPARE(ctrl.activeTitleColor(), origActiveColor);
        QCOMPARE(activeTitleColorBtn->property("color").value<QColor>(), QColor(origActiveColor));
        QCOMPARE(ctrl.decorationMode(), QStringLiteral("server"));
        QCOMPARE(modeSeg->property("value").toString(), QStringLiteral("server"));

        // Focused borderPackField discard + responsive clamp at 520px width.
        borderPackField->forceActiveFocus();
        QTRY_VERIFY(borderPackField->hasActiveFocus());
        borderPackField->setProperty("text", QStringLiteral("custom-pack"));
        QVERIFY(QMetaObject::invokeMethod(borderPackField, "textEdited"));
        QCOMPARE(ctrl.borderPack(), QStringLiteral("custom-pack"));
        ctrl.discard();
        QCOMPARE(borderPackField->property("text").toString(), QStringLiteral("border"));

        packPathField->setProperty("text", QStringLiteral("/tmp/test-surface-packs"));
        QVERIFY(QMetaObject::invokeMethod(addPackPathBtn, "clicked"));
        QCOMPARE(ctrl.surfacePackPaths().size(), 1);
        ctrl.discard();
        QVERIFY(ctrl.surfacePackPaths().isEmpty());

        host.window->resize(520, 640);
        QTRY_VERIFY(host.page->width() <= 520.0);
        QVERIFY(borderPackField->width() >= 120.0 && borderPackField->width() <= 200.0);
        QVERIFY2(host.warnings.isEmpty(), qPrintable(host.warnings.join(QLatin1Char('\n'))));
    }

    void renderWave2Screenshots()
    {
        const QString outDir = qEnvironmentVariable("PHOSPHOR_W2_SHOT_DIR");
        if (outDir.isEmpty()) {
            QSKIP("PHOSPHOR_W2_SHOT_DIR not set");
        }
        QVERIFY(QDir().mkpath(outDir));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        PhosphorControl::ApplicationController app;

        WorkspacesPageController workspacesCtrl(QStringLiteral("phosphor:workspaces"), &store);
        workspacesCtrl.setDynamic(false);
        workspacesCtrl.addName(QStringLiteral("Code"));
        workspacesCtrl.addName(QStringLiteral("Web"));

        SessionPageController emptySession(QStringLiteral("phosphor:session"), &store, nullptr);
        SessionPageController sessionCtrl(QStringLiteral("phosphor:session"), &store, nullptr);
        StartupDomain& startup = *sessionCtrl.startup();
        startup.addCommand(QStringLiteral("lambent"));
        startup.addCommand(QStringLiteral("kanshictl reload"));
        startup.setEveryReload(1, true);
        startup.setEnvironment({{QStringLiteral("MOZ_ENABLE_WAYLAND"), QStringLiteral("1")},
                                {QStringLiteral("SDL_VIDEODRIVER"), QStringLiteral("wayland")}});
        SessionPageController ownLock(QStringLiteral("phosphor:session"), &store, nullptr);
        ownLock.setLockCommand(QStringLiteral("swaylock --color 000000"));
        ownLock.setIdleLockTimeoutSec(0);
        ownLock.setIdleDpmsTimeoutSec(90);
        PrivacyPageController emptyPrivacy(QStringLiteral("phosphor:privacy"), &store);
        PrivacyPageController privacyCtrl(QStringLiteral("phosphor:privacy"), &store);
        privacyCtrl.addBlockedAppId(QStringLiteral("org.keepassxc.KeePassXC"));

        GesturesPageController gesturesCtrl(QStringLiteral("phosphor:gestures"), &store);
        gesturesCtrl.setBinding(QStringLiteral("pinch:4:in"), QStringLiteral("overview"));

        EffectsPageController effectsCtrl(QStringLiteral("phosphor:effects"), &store, nullptr);
        effectsCtrl.setWobblyEnabled(true);

        DecorationsPageController decorationsCtrl(QStringLiteral("phosphor:decorations"), &store);
        decorationsCtrl.addTitlebarButton(QStringLiteral("left"), QStringLiteral("pin"));

        struct ShotSpec
        {
            QString qmlType;
            QString slug;
            QObject* ctrl;
            int height;
            /// The place that the page shows, as in a link to it
            QString anchor = {};
            /// An item that gets a click before the picture, and whether it is a list
            QString pressed = {};
            bool isList = false;
        };
        const QString page = QStringLiteral("SessionPage");
        const QList<ShotSpec> specs{
            {QStringLiteral("WorkspacesPage"), QStringLiteral("workspaces"), &workspacesCtrl, 640},
            {page, QStringLiteral("session-idle-lock"), &emptySession, 480},
            {page, QStringLiteral("session-idle-lock-own"), &ownLock, 480},
            {page, QStringLiteral("session-idle-lock-list"), &emptySession, 480, QStringLiteral("lockCommand"),
             QStringLiteral("ownValueOptions"), true},
            {page, QStringLiteral("session-startup"), &sessionCtrl, 480, QStringLiteral("startupCommands")},
            {page, QStringLiteral("session-startup-add"), &sessionCtrl, 480, QStringLiteral("startupCommands"),
             QStringLiteral("startupCommandAdd")},
            {page, QStringLiteral("session-startup-list"), &sessionCtrl, 480, QStringLiteral("startupCommands"),
             QStringLiteral("startupCommandRuns0"), true},
            {page, QStringLiteral("session-startup-empty"), &emptySession, 480, QStringLiteral("startupCommands")},
            {page, QStringLiteral("session-environment"), &sessionCtrl, 480, QStringLiteral("sessionEnvironment")},
            {page, QStringLiteral("session-environment-add"), &sessionCtrl, 480, QStringLiteral("sessionEnvironment"),
             QStringLiteral("pairAdd")},
            {page, QStringLiteral("session-environment-empty"), &emptySession, 480,
             QStringLiteral("sessionEnvironment")},
            {QStringLiteral("PrivacyPage"), QStringLiteral("privacy"), &privacyCtrl, 360},
            {QStringLiteral("PrivacyPage"), QStringLiteral("privacy-empty"), &emptyPrivacy, 360},
            {QStringLiteral("GesturesPage"), QStringLiteral("gestures"), &gesturesCtrl, 820},
            {QStringLiteral("EffectsPage"), QStringLiteral("effects"), &effectsCtrl, 880},
            {QStringLiteral("DecorationsPage"), QStringLiteral("decorations"), &decorationsCtrl, 900},
        };

        for (const QString& scheme : {QStringLiteral("dark"), QStringLiteral("light")}) {
            for (const ShotSpec& spec : specs) {
                PageHost host;
                host.load(spec.qmlType, spec.ctrl, &app, 760, spec.height, scheme, true);
                if (QTest::currentTestFailed()) {
                    return;
                }
                if (!spec.anchor.isEmpty()) {
                    QVERIFY(QMetaObject::invokeMethod(host.page, "revealAnchor", Q_ARG(QVariant, spec.anchor)));
                    QVERIFY(QMetaObject::invokeMethod(host.page, "_cancelRevealHighlight"));
                }
                if (!spec.pressed.isEmpty()) {
                    QQuickItem* const pressed = findQuickItemByObjectName(host.window, spec.pressed);
                    QVERIFY2(pressed, qPrintable(spec.pressed));
                    if (spec.isList) {
                        QObject* const popup = pressed->property("popup").value<QObject*>();
                        QVERIFY(popup);
                        QVERIFY(QMetaObject::invokeMethod(popup, "open"));
                        QTRY_COMPARE(popup->property("opened").toBool(), true);
                    } else {
                        QVERIFY(QMetaObject::invokeMethod(pressed, "clicked"));
                    }
                }
                QTest::qWait(100);
                const QString path =
                    outDir + QLatin1Char('/') + spec.slug + QLatin1Char('-') + scheme + QStringLiteral(".png");
                host.saveCleanScreenshot(path);
                if (QTest::currentTestFailed()) {
                    return;
                }
            }
        }
    }
};

QTEST_MAIN(TestPhase14ControlModuleWave2Pages)
#include "test_phase14_control_module_wave2_pages.moc"
